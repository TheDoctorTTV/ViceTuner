# Data-only Frame Generation in retail GTA VI on firmware 14.xx

Engineering notes for the `fg-dataonly` branch: getting 30→60 Frame Generation
running on a **true-XOM retail copy** of GTA VI with no code cave, and what is
still wrong with its picture. This is the *why* and the *what we learned the hard way*,
not a setup guide.

Everything here was found on one console: a base PS5 (CFI-2015), firmware 14.42,
with a legitimate PSN digital copy of GTA VI, `PPSA01547` build `01.003.001`. None
of it decrypts, dumps or patches the game's code. The generator runs its own code
in its own memory; the game is only ever reached by redirecting its data pointers.

> The other data-only features (FPS cap, motion blur, render scale, graphics
> tiers) are now part of upstream ViceTuner mainline and are out of scope for this
> doc — this fork is Frame Generation only.

---

## 1. Why Frame Generation can't use a code cave (XOM)

On firmware 14.xx a signed retail eboot maps its `.text` with protection `0x4` —
execute, no read. This is hardware execute-only memory (XOM). Upstream's normal
Frame Generation installs its runtime into an executable `.text` cave, so it is
disabled on retail XOM copies (issue #131). Two ways of reaching the code are
actively dangerous:

- **`mdbg_copyout` lies.** A read of an execute-only page *returns success and
  copies nothing*; the destination buffer keeps whatever was in it. The old "eboot
  bytes do not match supported build" error was this — comparing against stale
  buffer data, not the game.
- **The kernel direct map crashes the console.** Reading those pages through DMAP
  raises `SYSTEM_XO_VIOLATION` and takes the whole system down (CE-118528-5),
  confirmed twice. **Never route a read or write of an execute-only mapping through
  DMAP.**

So we cannot read, verify or patch the game's code. Frame Generation has to run
*without* a code cave — the generator's code lives in the generator's own memory,
and the game is steered entirely through its readable (`r--`, RELRO vtables and
import slots) and writable (`rw-`, non-executable) data.

### Detecting XOM safely

Read the memory map with `KERN_PROC_VMMAP` (`proc_region_prot()` in `ps5_sys.c`)
and look at the protection on the eboot's code mapping. Execute-without-read means
XOM: never freeze the process (a frozen process never finishes mapping its eboot).
A second guard reads every value *twice* over two different fill bytes and trusts
only bytes that agree, catching the copy-nothing behaviour.

> **`prot=0x4` is not conclusive on its own.** On 14.42, a fake-signed / homebrew
> title can carry an execute-only label yet still be `mdbg`-readable (ordinary
> pages). Only a true retail SAMU-pinned eboot returns nothing to the double read.
> The double-read result, not the VMMAP label, is the reliable test.

---

## 2. Finding the build and the hook points without reading code

We can't fingerprint the game by reading `.text`. But the loader (`rtld`) relocates
pointers in the game's `.data.rel.ro` (RELRO), which *is* readable. The two upscaler
vtable slots — the TAA2U (base PS5) and PSSR (PS5 Pro) **Execute** slots — relocate
to known offsets from the eboot base. Read both, check they equal
`base + expected_rva`, and the build is identified with the correct ASLR base,
without touching code. Those same two Execute slots are what Frame Generation
redirects, and the slot the game's own upscaler calls each frame with the velocity
and depth buffers (§6.6).

Credit: the `01.003.001` upscaler addresses come from
[ps5-fgng](https://github.com/Swordpdf/ps5-fgng); the redirected-vtable reset idea
from [ps5-vicefx](https://github.com/windystrife/ps5-vicefx) / ps5-mvfg.

---

## 3. The core technique: redirect data pointers, don't patch code

Frame Generation changes behaviour without a single write to code, the same way the
data-only features do:

1. Find the target in writable data (an object pointing at a known vtable, or an
   import-table slot).
2. Build a **copy of the vtable** in unused `.bss` with one slot redirected — to the
   generator's function, or to a harmless `ret`. Point the object at the copy.
   Nothing in code changed: we edited one data pointer, and the "patched" vtable is
   data we wrote into empty data.
3. Where the game must *act* on the change, drive its **own** state machine — e.g.
   set the device-reset request byte (the one it sets on an HDR change) so it
   re-creates its render targets itself.
4. Do pointer swaps inside one brief `SIGSTOP`/`SIGCONT` so the game never runs in a
   half-changed state.

Frame Generation applies this across the whole present path: GTA's import-table
entries and the upscaler vtable slots are redirected to the generator's functions,
which live in the generator's own memory (§6).

---

## 4. The write safety rail

A stray write to the wrong place could hit code (and we've seen what touching code
does), so the whole session arms a guard: `proc_restrict_writes_to_data(1)`. Every
write is refused unless

- the memory map says the target is plain `rw-`, non-executable, **and**
- the page-table entry has the NX (no-execute) bit set.

Both must agree. The page-table writer (`ptwalk.c`) enforces the NX check
(`PTWALK_REFUSED`); `proc_write()` enforces the VMMAP check. This rail stays exactly
this strict during Frame Generation — it is why the `SetFlip` address had to be
moved into the generator's own memory instead of loosening the check (§6.3).

---

## 5. Load-time hazards Frame Generation must respect

Learned at the cost of crashes:

- **The game wipes a whole memory block (its `.bss`) about 0.28–0.37 s after
  launch.** Anything written there before the wipe is lost, and calling into it
  crashes the game. This defines the FG hook-in window (§6.2): hook only *after* the
  wipe.
- **A page becomes executable for good** if the game runs code from it once while
  the mapping is `rwx`. Any *other* page the game first touches in that window stays
  executable too, after which the write guard rightly refuses it. Keep generator
  data in the generator's own non-executable memory (§6.3, gotcha 2).
- **Reading the page our own code runs from strips its execute right** and crashes
  the game — the same copy-out hazard as the game's code. Identify a routine by data
  next to it, never by reading it back.
- **Large kernel copies froze the payload.** Writes go through a pipe in 1 KB pieces
  (`PTW_CHUNK`); a bigger single write hung it.

---

## 6. Data-only Frame Generation

Upstream disables Frame Generation on true-XOM retail copies (issue #131) because
its path installs a runtime into an executable `.text` cave, which XOM forbids. We
reached a **working 30→60 generator on the retail copy with no code cave** — and
have worked on its picture quality since. Both halves are documented here so neither is
lost again. In a hurry: §6.8 has the newest finding and the next step.

### 6.1 How it runs without patching game code

The generator's code lives in the **generator's own memory** (a 64 MB graphics
block GTA hands it, plus stub pages), never in GTA's `.text`. It is reached purely
by **redirecting data pointers** — GTA's import-table entries and the upscaler
vtable slots — to the generator's functions. Every redirect is an ordinary
`rw-`/`r--` data write that passes the §4 rail. This is the §3 technique applied to
the whole present path.

**Where the code lives and how it becomes executable** (`src/core/data_fg.c`). The code
does *not* run from the 64 MB block; that holds the frame buffers and scratch data. It
runs from an unused 16 KB page of GTA's own `.bss`, with its function table in the page
before it:

1. After the `.bss` wipe, write the runtime and a few small stubs to the page while it is
   still plain `rw-` data, so the §4 rail allows it.
2. Set the mapping to `rwx` with the SDK's `kernel_set_vmem_protection`.
3. Point a few busy import slots (`scePthreadMutexLock` and others) at the stubs. GTA then
   runs a `ret` in every 4 KB of the page, which makes those pages executable (47–71 ms).
4. Put the import slots and the `rw-` protection back. The pages stay executable.
5. Install the real hooks. Never read the code page again (§5).

The 64 MB is freed by shrinking one entry in GTA's heap table the moment the process
appears (`src/core/data_mem.c`). That is before the kind of copy is known, so it goes by
whether the *last* session was data-only: the first launch ever has to be repeated once.

**Seven hooks** make a working generator:

- GTA registers its two display buffers once, early in launch. The generator must be
  hooked into that pass so it can add its **two extra 4K buffers** for generated
  frames and claim its **64 MB**.
- A set of display / graphics-driver calls are redirected so the generator sees
  every frame and can submit GPU work.
- The **flip-rate** hook (confirmed working — GTA called it).
- **`SetFlip`** (the 7th, and the critical one): the call GTA uses to put each
  finished frame on screen. This is where the generator inserts its own frame
  between two real ones.

Six of the seven go in during the early window; `SetFlip` is linked by GTA a little
later and is hooked as soon as it appears (or added to a running game on reload, no
restart needed).

### 6.2 The launch timing window

Getting in at the right moment is most of the battle. Measured on this console:

| Time after launch | What happens |
| --- | --- |
| ~0.10 s | GTA's imports are linked. Earliest the slow prep work can start. |
| 0.28–0.37 s | GTA **wipes the memory block to zero.** Anything placed earlier is lost → crash. |
| ~0.37–0.66 s | **Safe window.** Write the code and install the hooks here. |
| ~0.66 s | Settings appear; the display buffers register very soon after. |

Install strategy that works: prepare the slow work right after imports link
(~0.10 s), leave markers in the memory and **watch for the wipe**, then the instant
the markers are gone write the code and install the hooks (~0.37 s) — before
settings, so the buffer-registration pass catches the generator's two extra buffers.
Fallback: if the wipe is missed, start when settings or the memory heaps appear.
fw14.13 started only at ~0.66 s and missed buffer registration by a fraction of a
second; hooking right after the wipe fixed it.

A standalone tracer payload (hooks GTA's display/graphics imports and logs the
timeline) is how the wipe window and the registration ordering were pinned down. It
is worth rebuilding before guessing at timing again.

### 6.3 Install gotchas and their fixes

1. **The memory wipe (0.28–0.37 s).** Stubs placed before it get erased and GTA then
   calls into erased memory → crash. Fix: hook only *after* the wipe.
2. **A page GTA touched while it was executable stays executable**, and the §4 guard
   then refuses to write there. The `SetFlip` address the generator must read is
   stored in the generator's **64 MB graphics memory** (never made executable), not
   on a page that may have flipped to executable. The safety check stays exactly as
   strict; the data moves instead.
3. **Our own hook blocked the `SetFlip` lookup.** The retry re-ran a check that
   expects GTA's *original* graphics-driver pointer, but our hook had already
   replaced it, so the check failed every retry. Fix: look `SetFlip` up directly,
   without re-running that check, and retry every 0.5 s until GTA has linked it.
4. **Large single writes froze the payload** — 1 KB chunks (§5).
5. **Restoring the page protection can fail.** One fg2 launch in two left the mapping `rwx`.
   The §4 guard then refused every write there, so the whole session gave up, FPS cap
   included. Why it failed is not known; a kernel map changing during the lookup is a
   guess. fg3 tries up to 10 times, with the game stopped from the second try on, and logs
   what the set call returned and what reads back. The guard is unchanged.
   In an fg4 launch, try 1 returned 0 (success) but the read back failed (-1); the retry
   then passed. So at least there, reading back was what failed.

### 6.4 The generator itself

`src/fg/fg_blend.s` is a native PS5 Oberon (gfx1013) compute shader. Smooth 2x and MOTION 2x
build the frame halfway between the last two real ones: each pixel takes both, moved along
the game's motion vectors, and checks them against depth. (Low-Latency mode, normal mode
only, warps just the newest frame forward by half a step.) It reads a velocity (RG16F) and a
depth (R32F) texture, both 2560x1440 here, whose descriptors the runtime copies at the
upscaler's Execute call (`FG_VEL_TD_OFF`, `FG_DEP_TD_OFF` in `fg_runtime.h`). The newest frame
is held back until the generated one was shown, so it costs about half a frame of latency.

### 6.5 What worked (step 1: plain 30→60)

With all seven hooks in and `SetFlip` hooked before GTA drew its first frame:

| Measure | Value |
| --- | --- |
| Rendered by GTA | ~30 FPS |
| Added by the generator | ~30 / s |
| Sent to the screen | ~60 FPS |
| Skipped frames | 0 |
| Output | 3840×2160 |

The generated-frame counter climbed steadily (281 → 644 over ~12 s) with no graphics
errors in that clip. GTA's own FPS counter still reads 30 (that's what GTA renders),
and input latency still feels like 30 — generated frames smooth motion, they don't
make the game respond faster.

### 6.6 Picture quality, build by build

During camera turns, **every second frame — the generated one — breaks up, while the
real frames stay clean.** Capturing 12 consecutive frames made it obvious, so this is not
a timing problem.

> **Correction.** This section used to blame stale velocity/depth descriptors, and said
> capturing them at the upscaler Execute slot had not been tried. The runtime already does
> that: `run_upscaler_frame()` in `fg_runtime.c` copies both descriptors on every
> TAA2U/PSSR Execute call, and the data-only install hooks that slot. Whether the captured
> descriptors are right in data-only mode has not been measured.

What the captured frames showed is torn blocks around trees, buildings and vehicles. The
leading explanation, not yet proven, is the shader's fallback: where it rejects a warped
pixel it copies the newest real frame *without moving it*, so while the camera turns that
patch lands in the wrong place. Motion blur probably makes it worse, because the blur is
not part of the motion data. Normal-mode users report similar ghosting at 30→60, which
also points away from the data-only install.

**Changes in `2.4.3b-fg2` (ran on the console: a little better, many artifacts left):**

- *Only the newer frame's pixel is rejected:* use the older frame's moved pixel. Before,
  this happened only at the screen edge.
- *Both are rejected:* use the newer frame's moved pixel, unless what it would bring along
  is UI or an object in front of this spot. Otherwise the unmoved pixel stays.
- Pixels that are still on screen (UI, the player's car shadow) keep the unmoved pixel.
- MOTION 2x and Enhanced HUD work in data-only mode. The warm-up counter moved to a page
  of its own, because GTA writing it during the `rwx` window is probably what left the
  settings page executable and so locked by the write guard (§5).

Up to fg5 the compiled shader could be 5264 bytes at most (`shader_code` in `fg_runtime.h`); fg2 used
5248. A larger change needs that table to grow, which also moves normal-mode data.

**Changes in `2.4.3b-fg3` (ran on the console; the restore worked on the first try):**

- Enhanced HUD keeps the fixed minimap box. In fg2 it dropped the box and relied on finding
  still edges, but the map moves and turns, so most of it was warped. That is the likely
  cause of the broken minimap; inside the box the map updates at 30 FPS. This shader is
  shared, so normal mode changes too.
- The page protection restore is retried (§6.3, item 5).

**What a 1440p60 recording of fg3 showed:** real frames clean, every generated one damaged,
so the faults blink at 30 Hz.

- The minimap box was too narrow. At 4K the map ends at x = 900 and its icons at about 932;
  the box ended at 707. The rest was warped and left a ghost corner.
- Yellow road signs vanished in every generated frame. MOTION 2x held the unmoved pixel
  wherever the warp brought in new yellow, a rule meant for the focus highlight. That is
  also flashing, see §6.7.
- Poles and wires broke up. Likely causes: the depth check rejects a pole in front of the
  sky although both move together in a camera turn, and the car shadow rule holds the old
  pixel wherever the background barely changed.

**Changes in `2.4.3b-fg4` (ran on the console):**

- The minimap box ends at x = 940 (4K), 627 (1440p) and 470 (1080p).
- If only one of the two source pixels lands in the minimap or reticle, the other is used.
  Before, both were dropped.
- The yellow rule is gone. The focus highlight may ghost a little.
- Another depth no longer rejects a pixel that moves like this one.
- The car shadow rule needs the same depth on both sides, as for a shadow on the road.

The shader and box are shared, so normal mode changes too.

**What a recording of fg4 in Smooth 2x showed** (four camera turns checked): the minimap is
clean, and slow and medium turns are mostly intact. In fast turns near poles still double,
and fences and trees tear. MOTION 2x was not recorded.

**Changes in `2.4.3b-fg5` (ran on the console: better, both modes close):**

- *Look ahead.* The shader took the motion of whatever is at a spot in the newest frame. A
  near object that was there halfway has already moved on, so its motion was never tried.
  Now the motion found one step along is tested too, and used if a nearer surface with that
  motion really passes over the spot. In a synthetic scene this cut wrong pixels in 5 of 13
  cases (2612 to 2162 in total) and made none worse. It needs depth, like the depth checks.
- To make room, the unused `diff_p` / `conf` values left the `dbg_mid` log line. The motion
  value next to them stays: `run_atw()` reads it.

The shader was then 5260 of 5264 bytes.

**What recordings of fg5 showed:** poles vanish where they cross plain sky. The shader holds
any pixel that barely changed between two real frames, because that is how it finds UI, but
plain sky does not change either. Measured on a lamp post in MOTION 2x: where the sky changed
by less than about 0.07 (sum of RGB), the generated frame was the unmoved newest frame and
the post was missing.

**Changes in `2.4.3b-fg6` (ran on the console: MOTION 2x now clearly better than Smooth):**

- *Sky or UI.* A barely changed pixel keeps its motion if it looks the same on both sides
  along that motion. The two places checked are `prev(p - d)` and `curr(p + d)`: the other
  pair is where a passing object itself is, so checking there would hide it again.
- *Leftover piece.* A source pixel that did not change is no longer refused as UI if it looks
  like what this spot showed one real frame earlier.
- `shader_code` grew from 5264 to 5776 bytes, so `fg_rt_syms` is 6336. In normal mode it lies
  in the zero tail of RELRO, which has room on 01.003.001 (documented tail). On the older
  builds it should fit up to the page end; the install refuses if that memory is not empty.
- In a synthetic scene with poles crossing plain sky, wrong pixels fell from 3748 to 1070.
  Fixed UI (a bar and text) had 8 wrong pixels over 22 cases, 0 before.

Risk to watch for: large flat UI, such as health bars, can be taken for background.

**What a recording of fg6 showed:** breakup where near objects cover or uncover others, a
shredded car shadow at highway speed, and doubled text drawn over the world (vehicle name,
SERVICES). The motion vectors and depth are the game's own, but only for the newest frame.

**Changes in `2.4.3b-fg7` (ran on the console):**

- *Depth history (data-only).* The shader saves each real frame's depth, and the next
  dispatch uses it to see what was really in front in the older frame. Before, that was
  guessed from the newest frame's depth and motion. It lives in `buf[3]`'s 32 MB, two halves
  of 16 MB. 2x mode did use `buf[3]`: it alternated two output buffers. With the history on
  it draws into `buf[2]` only, as it already did when sharpening was on. More skipped frames
  would point at that.
- *Look behind.* If p's surface is not found at p - d but something farther with another
  motion is, the surface had not arrived at the midpoint, so the background's motion is used.
- *Car shadow.* The hold needed the same depth within 1.22x (since fg4), and the look-ahead
  could switch it off (since fg5). On a fast road the depth between p and q changes more than
  that. Both limits are now 2x.
- The log says `depth history in use` with every summary.

Tested by running the whole shader text on synthetic scenes with a small interpreter: wrong
pixels in 7 turn and pass-by scenes fell from 98 to 59 per 1000 on average, none got worse.
The car shadow at 60 m/s went from 16.8 % wrong to 0 %, which reproduces and fixes the fault.
Normal mode has no history: 98 to 78, but objects passing a slow background got worse there
(125 to 139).

**What a recording of fg7 showed:** history in use (motion 2560x1440), 1 skipped frame in
9130, no more shards. Left: signs and trunks split in two, ghost edges beside the car, and a
speckled edge on moving shadows.

**Changes in `2.4.3b-fg8` (ran on the console: 1 skipped frame in 24500):**

- *Ghost edges.* fg7 took two depths up to 1.5x apart for one surface, to let a fast road
  pass. A sign near a wall fits that too. In the older frame it is now 1.1x, or 1.5x if the
  newer frame agrees.
- *Missing front edges.* The look-ahead only looked as far as the background moved. A near
  object moves further, so it now tries p - 1.5d as well, and the object may be only
  slightly nearer (1.04x, was 1.22x).
- *Speckled shadows.* The hold gave up where grain or noise changed a pixel by more than
  0.06. It now goes to 0.15 if the warp would bring in something much brighter. To keep it
  off real objects it needs a flat surface: depth halfway must be the average of both ends.
- `shader_code` grew to 6032 bytes (`fg_rt_syms` 6592); the shader is 5824.

Simulated (18 scenes, wrong pixels per 1000, fg7 to fg8): MOTION 2x 58.8 to 27.2, Smooth 2x
52.4 to 20.7, MOTION 2x without history as in normal mode 73.2 to 45.0. Shadow pixels wrong
at 18 to 60 m/s: 10 to 57 before, 0 after. One MOTION 2x scene got slightly worse (7.0 to 7.4).

**What a recording of fg8 showed:** large split objects mostly gone. In fast turns thin
things against the sky still break into specks, a seam shows near the screen edge, and there
is some ghosting beside the character.

**`2.4.3b-fg9`: carried motion, a different method (ran on the console, no crash)**

Until fg8 every output pixel guessed which surface lies over it halfway. Now each texel of the
newest frame carries itself there. Three dispatches in one command buffer, with a wait for the
GPU between them (`FG_PM4_CARRY`):

1. `fg_clear_main` empties the splat buffer.
2. `fg_carry_main`: every texel moves half a frame back and signs in at the four texels around
   its target with an atomic max of `depth << 17 | offset`, so the nearest surface wins.
3. `fg_blend_main` reads which texel lies over the pixel and takes its motion and depth. An
   empty spot was just uncovered: it takes the farthest neighbour, so the background. Both
   sides are then checked against each frame's own depth, as before.

- *UI.* An unchanged pixel is UI unless the picture is flat around it in at least three of four
  directions (sky, walls). Letters and bars are thinner than that. Unchanged pixels over
  something that hardly moves are always held: with a still camera nothing tells UI from
  background, and an object passing behind UI must not be drawn over it.
- *Shadows.* The fg8 rule, unchanged: only on one flat surface.
- *Soft fade.* Where neither side passes its checks, both are averaged instead of picking one.
- *Memory.* Depth history is now half floats: 2 x 8 MB, then 16 MB for the splat buffer.
- *Classic Method* in the dashboard brings the fg8 method back, live. The extra passes are only
  in the command buffer if GTA was started with it off, so going back needs a new launch.
- *Guard.* `/data/vicetuner/fg_carry_trying` exists until 600 frames were generated. If it is
  still there at the next launch, the last one did not survive and the classic method is used.
- `shader_code` is 8192 bytes (shader 8004), `fg_rt_syms` 8848. Normal mode has a NOP where the
  passes would be, so its only change is one more background check on the older frame.
- Motion of more than 255 x 127 texels per half frame does not fit and counts as empty.

Simulated (26 scenes with UI, soft edges and diagonal motion; wrong pixels per 1000, fg8 to
fg9): MOTION 2x 34.5 to 13.4, Smooth 2x 28.4 to 7.1. UI: at most 3 per 1000 wrong, 10 before.
Shadow pixels wrong: 0. Four MOTION 2x scenes (player in front, sign on a plain wall) got
about 1 per 1000 worse.

**What a recording of fg9 showed:** 28.8 generated frames per second over 11 minutes, 1
skipped in 19268. fg8 managed 28.9, so the two extra passes cost nothing visible. Poles,
people, bikes and buildings hold together in turns, and a chain-link fence goes soft instead
of falling apart. Left: specks around leaves, tree tops in the upper part of the screen,
doubled compass icons while turning, and near objects while driving (§6.8).

**Still open:**

1. The UI. The shader sees only the finished picture and guesses at UI from still pixels
   and fixed boxes. The real fix is GTA's own UI layer, as ps5-fgng uses, found without
   reading code.
2. Motion blur is not in the motion data, so it should be off while generating.
3. Areas that neither real frame shows cannot be recovered, only hidden better.
4. A seam near the screen edge in turns. New scenery is in only one of the two frames there,
   and GTA's darkened corners probably get moved along with the picture.
5. Text drawn over the world (vehicle name, SERVICES) and bars that fade still double.

### 6.7 The photosensitivity rule

Separate from the MV problem, but it governs any version that reaches the screen:
rapid full-screen flashing is a photosensitivity hazard. The visual filters were
dropped because they flickered fast between stock and the chosen look. **Anything
that changes the whole picture every frame must be checked for a strobing pattern
before it is presented** — generated frames included.

### 6.8 Motion and depth are one frame ahead of the picture (found in fg9)

The most important open finding. It comes from a recording only; nothing measured it on the
console yet.

While driving past a lamp post, the generated frame should show it halfway between the real
frames before and after it. Instead the lamp stays where the *newer* frame has it, and a
lamp-shaped hole full of specks appears farther along. Lamp positions in the 1440p recording
(x in pixels, from the left of the crop):

| Generated between | Lamp should be at | Hole seen at | Halfway to the next real frame |
| --- | --- | --- | --- |
| 82 and 146 | 114 | 190 | 186 |
| 146 and 226 | 186 | 275 | 278 |
| 226 and 330 | 278 | 397 | 400 |

Halfway back from a wrong sign of the motion would be 178, 266 and 382, which fits worse. A
near railing in the same recording shows the same. So the splat buffer places the lamp
correctly for frames N and N+1, while the picture is from N-1 and N: **the velocity and depth
textures already hold frame N+1 when the passes run.**

- It has probably been so since fg1. In a steady turn N and N+1 move alike, so it mostly
  works there. With near objects passing by it does not. Many of the ghosts fixed one by one
  in §6.6 may come from this.
- Not known is why. `fg_hook_submit_dcb` holds back the next `sceAgcDriverSubmitDcb` until the
  passes are done (`fg_done_head`), and the log counts one such call per frame. A guess: part
  of the next frame reaches the GPU through another libSceAgcDriver function that is not
  hooked. Another: the descriptors are copied for the wrong frame.

**Next step (`fg10`), measure first:** log which libSceAgcDriver submit functions the game
imports, whether the velocity and depth descriptors change between frames, and whether their
contents change while the passes run. Then fix the cause. Keeping our own copy of velocity and
depth instead would need about 66 MB, and only 32 MB are free. Retune the rules of §6.6
afterwards: some of them only exist because of this.

### 6.9 How the shader is tested without the console

A small Python/numpy interpreter ran the text of `fg_blend.s` for every pixel of made-up scenes
(poles, signs, fences, a perspective road with a car shadow, UI on top), with exact motion and
depth, and counted pixels that differ from the true in-between picture. It reproduced the car
shadow fault and the speckled shadow edge seen on the console, and both fixes held there. It is
not in this repository. Two limits: it assumed motion and depth of the right frame, so it could
not show §6.8, and early scenes had no noise, which hid the speckles.

The other tool is comparing frames of a 60 FPS recording: every second one is generated.

### 6.10 Ideas and dead ends

- *Reference.* NVIDIA's video frame generation on a PC with a capture card looks cleaner. Where
  it is unsure it blurs, which is far less visible than hard shards. The soft fade in fg9 copies
  that. The same turn through both would make a good comparison.
- *Sharpening (RCAS) stays off.* At 60 Hz only generated frames would get it, so the picture
  would alternate at 30 Hz (§6.7).
- *UI layer.* The Execute hook probably also sees the picture before the UI is drawn, but
  before tone mapping, so its colours would have to be matched to the final picture first.
- *Better graphics settings.* `CSettingsManager` can be changed live in data-only mode. Stock on
  this base PS5: shadows 2, soft shadows 2, reflections 0, volumetrics 1/1, RT BVH 2, GI 1. Higher
  levels are untested and may need memory the game does not have.

---

## 7. Status

As of 2026-12-25, `2.4.3b-fg9`, alpha quality. A 30→60 frame generator runs on a retail XOM copy
with no code cave, first on `2.4.2-fw14.16`, since then on v2.4.3b. It installs before the normal
data-only session starts, which then accepts the hooked upscaler slot and holds the FPS cap at
30. The last sessions ran 11 and 15 minutes with one skipped frame each.

- Tested on one console only (see the top). Base PS5 only.
- The very first launch has to be repeated once (§6.1).
- Next: §6.8. After that the leftovers in §6.6.

### Building and releasing

`.github/workflows/fork-frame-generation.yml` is this fork's own Action. Upstream's `build.yml`
stays as it is and disabled here: on `main` it would publish a "latest" release and rewrite
`repo.json`.

- **Push to `fg-dataonly`:** runs the four host tests, builds with `build.sh`, and attaches the
  ELF to the run. Changes to `*.md` files alone do not start it.
- **Actions → Frame Generation (fork) → Run workflow:** the same, then a pre-release tagged
  `v<TOOL_VERSION>-alpha` or `-beta`. It refuses a version that is already out, so raise
  `TOOL_VERSION` and `VT_VERSION` first.
- The release text is `.github/frame-generation-release.md`. Keep its known problems current.
- `./build.sh` on a PC does not run the host tests.
