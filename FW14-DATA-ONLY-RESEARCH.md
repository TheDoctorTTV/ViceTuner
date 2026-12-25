# Running our own code in a retail GTA VI on firmware 14.xx

Engineering notes for ViceTuner's data-only work on firmware 14.xx retail copies,
and for the in-progress **data-only Frame Generation** effort (`fg-dataonly`
branch). This is the *why* and the *what we learned the hard way*, not a setup
guide. For how to use data-only mode, see [SETTINGS.md](SETTINGS.md).

Everything here was found on one console: a base PS5 (CFI-2015), firmware 14.42,
with a legitimate PSN digital copy of GTA VI, `PPSA01547` build `01.003.001`. None
of it decrypts, dumps or modifies the game's code. It changes only the game's own
plain data while the game runs, or runs the generator's own code in the
generator's own memory — never a write to the game's code.

> **Status note.** The core data-only features described here as techniques —
> FPS cap, motion blur, base-PS5 render scale and the graphics tiers — are now
> part of upstream ViceTuner mainline (v2.4.3b: live render scale, XOM Data-Only
> mode, the `prot=0x4` probe). This document keeps the *techniques* and the
> hazards they taught, because Frame Generation is built on the same ground; it
> does not re-document the shipped feature UI.

---

## 1. The wall: execute-only code (XOM)

On firmware 14.xx a signed retail eboot (PSN download or disc) maps its `.text`
with protection `0x4` — execute, no read. This is hardware execute-only memory
(XOM). The normal code-patching approach does not work here, and two ways of
reaching the code are actively dangerous:

- **`mdbg_copyout` lies.** A read of an execute-only page *returns success and
  copies nothing*. The destination buffer keeps whatever was in it. The old
  "eboot bytes do not match supported build" error was this: it was comparing
  against stale buffer data, not against the game.
- **The kernel direct map crashes the console.** Reading those pages through DMAP
  raises `SYSTEM_XO_VIOLATION` and takes the whole system down (CE-118528-5). This
  was confirmed twice, once by us and once by another tester. **Never route a read
  or write of an execute-only mapping through DMAP.**

So on 14.xx we cannot read the game's code, cannot verify it byte-for-byte, and
cannot patch it. Anything that classically needs a code cave inside `.text`
(120 Hz, the upscaler hooks, visual presets, FOV, weather) is off the table for a
retail copy. **Frame Generation is the one exception we are chasing** — not because
it patches code, but because it runs the generator's code in the generator's *own*
memory and only redirects the game's data pointers to reach it (see §6).

What *is* reachable: the game's readable data (`r--`, the RELRO vtables and import
slots) and its writable data (`rw-`, non-executable). Data-only mode is built
entirely on those.

### Detecting it safely

Before freezing or touching anything, read the memory map with `KERN_PROC_VMMAP`
(`proc_region_prot()` in `ps5_sys.c`) and look at the protection on the eboot's
code mapping. Execute-without-read means XOM: switch to data-only mode and never
freeze the process (a frozen process never finishes mapping its eboot). A second
guard reads every value *twice* over two different fill bytes and only trusts bytes
that agree — this catches the copy-nothing behaviour anywhere it might still
happen.

> **`prot=0x4` is not conclusive on its own.** On 14.42, a fake-signed / homebrew
> title can carry an execute-only label yet still be `mdbg`-readable (ordinary
> pages). Only a true retail SAMU-pinned eboot returns nothing to the double read.
> The double-read result, not the VMMAP label, is the reliable test.

---

## 2. Identifying the build without reading code

We can't fingerprint the game by reading bytes of `.text`. But the loader (`rtld`)
relocates pointers in the game's `.data.rel.ro` (RELRO), which *is* readable. Two
upscaler vtable slots — the TAA2U (base PS5) and PSSR (PS5 Pro) **Execute** slots —
are relocated to known offsets from the eboot base. Read both, check they equal
`base + expected_rva`, and the build is identified with the correct ASLR base,
without ever touching code. Those same two Execute slots are the ones Frame
Generation redirects (§6).

---

## 3. The reusable technique: the redirected-vtable trick

The shipped features (FPS cap, motion blur, render scale, graphics tiers) all come
down to holding a value in the game's own `rw-`/`r--` data and putting it back when
the game overwrites it — never a write to code. Those are upstream now. The one
piece worth keeping here, because Frame Generation reuses it, is how we change
*behaviour* without touching code:

1. Find the target object in writable data (e.g. an upscaler object: a pointer to
   a known vtable, with two equal plausible scale floats at `+0x90`).
2. Build a **copy of its vtable** in unused `.bss`, with one slot redirected — for
   render scale, the "virtual size" reset slot is pointed at that function's final
   `ret`, so the reset becomes a no-op. Point the object at the copy. Nothing in
   code changed: we edited a single data pointer, and the "patched" vtable is data
   we wrote into empty data.
3. Drive the game's own state machine to apply the change — e.g. set the game's
   **device-reset request** (the same byte it sets when HDR changes) so it
   re-creates its render targets at the new size at its next safe point.
4. Do it in one brief `SIGSTOP`/`SIGCONT` so the game never runs in a half-changed
   state.

Render scale could only ever be *lowered*, once, during load: raising it in a
running game draws a frame at the new larger size into the old smaller images and
crashes. That constraint is the same reason Frame Generation must get its extra
buffers registered during the game's own early buffer-registration pass (§6).

Credit: the reset mechanism and volumetrics fix come from
[ps5-vicefx](https://github.com/windystrife/ps5-vicefx) / ps5-mvfg; the
`01.003.001` addresses from [ps5-fgng](https://github.com/Swordpdf/ps5-fgng).

---

## 4. The safety rail

Because a stray write to the wrong place could hit code (and we've seen what
reading or touching code does), data-only mode arms a guard for its whole session:
`proc_restrict_writes_to_data(1)`. Every write is refused unless

- the memory map says the target is plain `rw-`, non-executable, **and**
- the page-table entry has the NX (no-execute) bit set.

Both must agree. The page-table writer (`ptwalk.c`) enforces the NX check itself
(`PTWALK_REFUSED`), and `proc_write()` enforces the VMMAP check. If the build or
the values aren't what's expected, nothing is written at all. This rail stays
exactly as strict during Frame Generation — it is why the SetFlip-address write had
to move (§6, gotcha 2).

---

## 5. Things that cost crashes to learn

Dead ends and hazards, kept so nobody repeats them. Several of these are load-time
facts that Frame Generation depends on directly.

- **The game wipes a whole block of memory (its `.bss`) about 0.28–0.37 s after
  launch.** Anything written there before the wipe is lost, and calling into it
  crashes the game. Settings data appears at about 0.65 s. This is the single most
  important timing fact for Frame Generation (§6): the safe hook-in window opens
  *after* the wipe.
- **A page becomes executable for good** if the game runs code from it once while
  the mapping is `rwx`. Any *other* page the game first touches in that window also
  stays executable, after which the data-write guard rightly refuses it. Keep data
  on a page the game already owns, or in the generator's own non-executable memory.
- **Reading the page our own code runs from strips its execute right** and crashes
  the game — the same copy-out hazard as the game's code. Identify a routine by
  data next to it, never by reading it back.
- **An Execute-slot hook runs too late** for picture filters: the game has already
  read its timecycle table. Applying filters from a busy import
  (`scePthreadMutexLock`) races the game and flickers.
- **Large kernel copies froze the payload.** Copies go through a pipe in 1 KB
  pieces (`PTW_CHUNK`); a bigger single write hung it.

---

## 6. Data-only Frame Generation

This is the open frontier and the reason for the `fg-dataonly` branch. Upstream
disables Frame Generation on true-XOM retail copies (issue #131) because its normal
path installs a runtime into an executable `.text` cave, which XOM forbids. We
reached a **working 30→60 generator on the retail copy with no code cave** — and
then hit one hard problem that is still unsolved. Both halves are documented here
so neither is lost again.

### 6.1 How it runs without patching game code

The generator's code lives in the **generator's own memory** (a 64 MB graphics
block GTA hands it, plus stub pages), never in GTA's `.text`. It is reached purely
by **redirecting data pointers** — GTA's import-table entries and the upscaler
vtable slots — to point at the generator's functions. Every redirect is an
ordinary `rw-`/`r--` data write that passes the §4 safety rail. This is the §3
redirected-vtable trick applied to the whole present path.

**Seven hooks** make a working generator:

- GTA registers its two display buffers once, early in launch. The generator must
  be hooked into that registration pass so it can add its **two extra 4K buffers**
  for generated frames and claim its **64 MB**.
- A set of display / graphics-driver calls are redirected so the generator sees
  every frame and can submit work to the GPU.
- The **flip-rate** hook (confirmed working — GTA called it).
- **`SetFlip`** (the 7th, and the critical one): the call GTA uses to put each
  finished frame on screen. This is where the generator inserts its own frame
  between two real ones.

Six of the seven go in during the early window; `SetFlip` is linked by GTA a little
later and is hooked as soon as it appears (or added to a running game on reload,
no restart needed).

### 6.2 The launch timing window

Getting in at the right moment is most of the battle. Measured on this console
(see §5 for the wipe):

| Time after launch | What happens |
| --- | --- |
| ~0.10 s | GTA's imports are linked. Earliest the slow prep work can start. |
| 0.28–0.37 s | GTA **wipes the memory block to zero.** Anything placed earlier is lost → crash. |
| ~0.37–0.66 s | **Safe window.** Write the code and install the hooks here. |
| ~0.66 s | Settings appear; the display buffers register very soon after. |

Install strategy that works: prepare the slow work right after imports link
(~0.10 s), leave markers in the memory and **watch for the wipe**, then the instant
the markers are gone write the code and install the hooks (~0.37 s) — before
settings, so the buffer-registration pass catches the generator's two extra
buffers. Fallback: if the wipe is missed, start when settings or the memory heaps
appear. fw14.13 started only at ~0.66 s and missed buffer registration by a
fraction of a second; hooking right after the wipe fixed it.

A standalone tracer payload (hooks GTA's display/graphics imports and logs the
timeline) is how the wipe window and the registration ordering were pinned down. It
is worth rebuilding before guessing at timing again.

### 6.3 Install gotchas and their fixes

1. **The memory wipe (0.28–0.37 s).** Placing stubs before it gets them erased and
   GTA then calls into erased memory → crash. Fix: hook only *after* the wipe.
2. **A page that GTA touched while it was executable stays executable**, and the
   §4 guard then refuses to write there. The `SetFlip` address has to be stored for
   the generator to read — store it in the generator's **64 MB graphics memory**
   (never made executable), not on a page that may have been flipped to executable.
   The safety check stays exactly as strict; the data moves instead.
3. **Our own hook blocked the `SetFlip` lookup.** The retry re-ran a safety check
   that expects GTA's *original* graphics-driver pointer, but our hook had already
   replaced that pointer, so the check failed on every retry. Fix: look `SetFlip`
   up directly, without re-running that check, and retry every 0.5 s until GTA has
   linked it.
4. **Large single writes froze the payload** — 1 KB chunks (§5).

### 6.4 The generator itself (already good)

The compute shader is **not** the problem. `src/fg/fg_blend.s` is a native PS5
Oberon (gfx1013) shader that does *Forward MCFG (N+0.5)*: it **warps only the
latest real frame forward by +0.5× its motion vectors**, with disocclusion
handling and a HUD guard, for zero double-image ghosting. It reads a velocity
(RG16F) and a depth (R32F) texture descriptor (`FG_VEL_TD_OFF`, `FG_DEP_TD_OFF` in
`fg_runtime.h`). It is resolution-independent and identical across v2.4.2 and
v2.4.3b — i.e. a proper motion-vector frame generator, not a naive blend.

### 6.5 What worked (step 1: plain 30→60)

With all seven hooks in and `SetFlip` hooked before GTA drew its first frame:

| Measure | Value |
| --- | --- |
| Rendered by GTA | ~30 FPS |
| Added by the generator | ~30 / s |
| Sent to the screen | ~60 FPS |
| Skipped frames | 0 |
| Output | 3840×2160 |

The generated-frame counter climbed steadily (281 → 644 over ~12 s) with no
graphics errors in that clip. Note: GTA's own FPS counter still reads 30 (that's
what GTA renders), and input latency still feels like 30 — generated frames smooth
motion, they don't make the game respond faster.

### 6.6 The unsolved problem: feeding correct motion vectors

During camera turns, **every second frame — the generated one — breaks up, while
the real frames stay clean.** Capturing 12 consecutive frames made it obvious. The
shader is fine and motion-vector-aware (§6.4), so this is **not** a timing or
blend-naivety problem: it is that, in data-only mode, we could not reliably hand
the shader the **correct, current velocity and depth buffers**. When the camera
turns, motion-vector magnitude is large, and a stale or mismatched MV/depth
descriptor warps the frame into garbage.

Upstream's exec-cave version wires those descriptors from *inside* GTA's render
pipeline (code). The data-only path must instead **capture the velocity/depth
buffer descriptors via the pointer redirects it already places** — the TAA2U/PSSR
Execute slot (§2) sees the MV + depth buffers each frame, since the game's own
upscaler consumes them. Making that capture correct on every frame, without a code
hook, is the open research question. This is most likely what the earlier note
meant by "the fix needs code we can't make on XOM" — but it has not been proven
impossible; it has not been tried with the Execute-slot descriptor capture.

How other frame generators avoid this exact artifact, for reference:

- **Motion vectors** — warp along per-pixel motion instead of blending (the cure
  for camera-turn breakup). Already in our shader; the problem is *feeding* it.
- **Depth + disocclusion** — handle areas revealed between frames instead of
  smearing them. Already in the shader.
- **HUD / UI guard** — exclude the HUD from the warp so it doesn't ghost; generated
  frames look worst on the HUD and fast edges. Already in the shader.

So of the four industry techniques, three are done; the missing link is correct MV
feeding under a data-only install.

### 6.7 Not to be confused with the filters

Visual filters were dropped for a different reason: they flickered extremely fast
between stock and the chosen look. Rapid full-screen flashing is a photosensitivity
hazard, so **anything that changes the whole picture every frame must be protected
against flashing before it reaches the screen.** That rule stands for any future
attempt, Frame Generation included — the generated frames must be validated to not
introduce a strobing pattern before they are presented.

---

## 7. The honest limits

Data-only mode reliably gets: FPS cap, motion blur, base-PS5 render scale, low
shadows / reflections / volumetrics / RT BVH, and LOD scale — all now in upstream
mainline. Beyond that, anything needing a code cave inside `.text` needs a
decrypted copy loaded as a fake-signed executable (FSELF); on 14.xx even a
fake-signed copy has mapped its code execute-only in every report we found, so
full mode on 14.xx is unproven, not merely unimplemented.

**Frame Generation is the live exception.** A working 30→60 generator runs on a
retail XOM copy with no code cave; the one thing standing between it and a shippable
feature is correct motion-vector feeding during camera motion (§6.6). That is the
next problem to solve on the `fg-dataonly` branch.
