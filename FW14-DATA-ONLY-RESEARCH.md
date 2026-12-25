# Running our own code in a retail GTA VI on firmware 14.xx

Engineering notes for the `feature/fw14-data-only` fork. This is the *why* and the
*what we learned the hard way*, not a setup guide. For how to use data-only mode,
see [SETTINGS.md](../SETTINGS.md); the code lives in `src/core/data_only.*`,
`data_scale.*` and `data_gfx.*`.

Everything here was found on one console: a base PS5 (CFI-2015), firmware 14.42,
with a legitimate PSN digital copy of GTA VI, `PPSA01547` build `01.003.001`. None
of it decrypts, dumps or modifies the game's code. It changes only the game's own
plain data while the game runs, the same kind of writes the game makes to itself.

---

## 1. The wall: execute-only code (XOM)

On firmware 14.xx a signed retail eboot (PSN download or disc) maps its `.text`
with protection `0x4` — execute, no read. This is hardware execute-only memory
(XOM). The normal ViceTuner approach does not work here, and two ways of reaching
the code are actively dangerous:

- **`mdbg_copyout` lies.** A read of an execute-only page *returns success and
  copies nothing*. The destination buffer keeps whatever was in it. The old
  "eboot bytes do not match supported build" error was this: it was comparing
  against stale buffer data, not against the game.
- **The kernel direct map crashes the console.** Reading those pages through DMAP
  raises `SYSTEM_XO_VIOLATION` and takes the whole system down (CE-118528-5). This
  was confirmed twice, once by us and once by another tester. **Never route a read
  or write of an execute-only mapping through DMAP.**

So on 14.xx we cannot read the code, cannot verify it byte-for-byte, and cannot
patch it. Everything the normal mode does with code caves (Frame Generation,
120 Hz, the upscaler hooks, visual presets, FOV, weather) is off the table.

What *is* reachable: the game's readable data (`r--`, the RELRO vtables and import
slots) and its writable data (`rw-`, non-executable). Data-only mode is built
entirely on those.

### Detecting it safely

Before freezing or touching anything, read the memory map with
`KERN_PROC_VMMAP` (`proc_region_prot()` in `ps5_sys.c`) and look at the protection
on the eboot's code mapping. Execute-without-read means XOM: switch to data-only
mode and never freeze the process (a frozen process never finishes mapping its
eboot). A second guard, `data_only_read()`, reads every value *twice* over two
different fill bytes and only trusts bytes that agree — this catches the
copy-nothing behaviour anywhere it might still happen.

---

## 2. Identifying the build without reading code

The normal mode fingerprints the game by reading bytes of `.text`. We can't. But
the loader (`rtld`) relocates pointers in the game's `.data.rel.ro` (RELRO), which
*is* readable. Two upscaler vtable slots — the TAA2U and PSSR "Execute" slots —
are relocated to known offsets from the eboot base. Read both, check they equal
`base + expected_rva`, and the build is identified with the correct ASLR base,
without ever touching code. (`data_only_identify()`.)

---

## 3. What works, and how

All of these hold a value in the game's own data and put it back when the game
overwrites it. Nothing is ever written to code.

### FPS cap (live)
The frame-time globals are plain `rw-` data: target frame time (µs), two
frame-time floors (seconds, float), and the frame-lock request byte. To unlock to
60 the floors must drop *before* the frame time, or the game briefly runs too
fast; going back to 30, the frame time must rise first, for the same reason.
Setting the frame-lock byte to `0xff` (auto) makes the game recompute its flip
rate. The timers set game speed, so while the game keeps resetting them (menus,
loading) they are re-checked every tick. (`data_only.c`.)

### Motion blur (live)
A single byte in the same data. We only ever undo our own zero, and keep relearning
the game's real value, so we never fight the player's in-game setting.

### Render scale — base PS5 only (launch-time)
This is the subtle one. The base-PS5 upscaler object holds two scale floats at
`+0x90`. Writing them alone does nothing, because the object's "virtual size"
function resets them on every query, and the game only sizes its render targets
when it builds its renderer. The trick (`data_scale.c`):

1. Find the upscaler object in writable data (a pointer to the known vtable, with
   two equal plausible scales at `+0x90`).
2. Build a **copy of its vtable** in unused `.bss`, with the size-reset slot
   redirected to land on that function's final `ret` — so the reset becomes a
   no-op. Point the object at the copy. This changes behaviour without touching
   code: we edit a data pointer, and the "patched" vtable is data we wrote to
   empty data.
3. Write the scale, then set the game's **own device-reset request** — the same
   byte it sets when HDR changes — so the game re-creates its images at the new
   size at its next safe point.
4. Do all of this in one brief stop of the game (`SIGSTOP`/`SIGCONT`), so it never
   runs with a scale its images weren't made for.

Below 1440p the game's fog buffer keeps its old size and shows flickering squares,
so `VolumetricsRaymarchResolutionUnclamped` is turned on in the same reset.

**Only ever lowered, once, during load.** Raising the scale in a running game
crashed it: for about a frame the game draws at the new, larger size into the old,
smaller images. The scale can't exceed stock (67%) at all, because some targets
are sized once at boot.

Credit: the reset mechanism and the volumetrics fix come from
[ps5-vicefx](https://github.com/windystrife/ps5-vicefx) / ps5-mvfg; the
`01.003.001` addresses from [ps5-fgng](https://github.com/Swordpdf/ps5-fgng).

### Graphics tiers — shadows, volumetrics, RT BVH, LOD (launch-time)
The game copies its graphics tiers from a settings object several times during
startup. Instead of patching the copying code, we hold the wanted values in that
object from launch, and the game picks them up itself. The LOD scale also lives in
a second place, the renderer's own copy, which the game resets to 1.00 shortly
after applying — so that copy is held too. (`data_gfx.c`.)

---

## 4. The safety rail

Because a stray write to the wrong place could hit code (and we've seen what
reading code does), data-only mode arms a guard for its whole session:
`proc_restrict_writes_to_data(1)`. Every write is refused unless

- the memory map says the target is plain `rw-`, non-executable, **and**
- the page-table entry has the NX (no-execute) bit set.

Both must agree. The page-table writer (`ptwalk.c`) enforces the NX check itself
(`PTWALK_REFUSED`), and `proc_write()` enforces the VMMAP check. If the build or
the values aren't what's expected, nothing is written at all.

---

## 5. Things that cost crashes to learn

These are dead ends and hazards, kept so nobody repeats them. Most are not in the
code any more.

- **The game wipes its entire `.bss` about 0.28–0.37 s after launch.** Anything
  written there before the wipe is lost, and calling into it crashes the game.
  Settings data appears at about 0.65 s. Wait the game out; don't race it.
- **A `.bss` page becomes executable for good** if the game runs code from it once
  while the mapping is `rwx`. Any *other* page the game first touches in that
  window also stays executable, after which the data-write guard rightly refuses
  it. Keep data on a page the game already owns (we use `vt_tc_shm`).
- **Reading the page our own code runs from strips its execute right** and crashes
  the game — the same copy-out hazard as the game's code. Identify a routine by
  data next to it, never by reading it back.
- **An Execute-slot hook runs too late** for picture filters: the game has already
  read its timecycle table. Applying filters from a busy import
  (`scePthreadMutexLock`) races the game and flickers.
- **Large kernel copies froze the payload.** Copies go through a pipe in 1 KB
  pieces (`PTW_CHUNK`); a bigger single write hung it.

---

## 6. Frame Generation: why it isn't here

30→60 Frame Generation *did* run on the retail copy with no skipped frames — this
is possible because it rides on data and the redirected-vtable trick, not on code
patches. But **every generated frame tore during camera turns**, and the fix would
need real code changes we can't make on XOM. It was removed at the owner's request.

The visual filters were dropped for a worse reason: they flickered extremely fast
between stock and the chosen look. Rapid full-screen flashing is a photosensitivity
hazard, so **anything that changes the whole picture every frame must be protected
against flashing before it ever reaches the screen.** That rule stands for any
future attempt.

---

## 7. The honest limits

Data-only mode gets: FPS cap, motion blur, base-PS5 render scale, low shadows /
reflections / volumetrics / RT BVH, and LOD scale. Everything else in ViceTuner's
full feature set needs readable, patchable code: a decrypted copy loaded as a
fake-signed executable (FSELF). As of this writing, on 14.xx, even a fake-signed
copy still mapped its code execute-only in every report we found — so full mode on
14.xx is unproven, not merely unimplemented. Data-only is what a retail copy can
safely do today.
