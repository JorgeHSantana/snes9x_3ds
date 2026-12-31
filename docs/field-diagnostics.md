# Field diagnostics: logs, numbers, probes, sending

How a problem on a console reaches the developer, and what the emulator
measures about itself. State as of Stable v2.4 (2026-09-27).

## 1. The session log

`Enable Logging` (Emulation tab) writes `sd:/3ds/snes9x_3ds/debug_v<ver>_session.log`,
truncated at every start; the choice is latched at boot (restart after
changing it). Lines carry `[SS.mmm]` since start, or `       | ` when
several land in the same millisecond.

The log never touches the SD from the emulation thread (issue #59): lines
go to a two-chunk spool (`log_spool.h`, 2 × 32 KiB) and a lowest-priority
writer thread on the mixer's core drains a chunk when it fills or once a
second (`3dslog.cpp`, started by `snd3dsInitialize`; on the caller's core
when NDSP is absent, e.g. Azahar). A writer that falls behind costs
dropped lines, counted and announced by the next line that fits
(`[log] N lines dropped`), never a wait. The crash tail is kept the old
way: menu iterations, exit, ROM unload, the updater and autosave call
`log3dsFlush()`, which waits for the writer and drains synchronously.
The `[sig]` register-signature line is throttled (8 per 60 frames, a value
flipping every frame logged once, a summary of what was dropped).

## 2. Numbers in the log

| line | cadence | meaning |
|---|---|---|
| `[perf][frame] 300 frames: load avg=N% max=N% over-budget=N skipped-draws=N blur=… shadow-draws/frame=N soft=N rows=HHH glow-draws/frame=N glow=HHH \| 3d=on/off edge=N sh=N gm=N src=N spread=N halo=N persist=N rel=N bright=N \| us/frame core=N (ppu=N) draw=N fx=N flush=N gpuwait=N gpu=N draws=N verts=N culled=N idle=N aidle=N` | 5 s | the emulation thread's share of the frame budget (input + core + render submission, not the vsync wait); frames over 100 %; draws the pacer skipped; Blur Auto tier; shadow and glow draw calls per frame (both eyes, the editor's preview excluded) and their row masks; whether the 3D slider was up, the edge mode, the Shadows/Glow switches, the glow source, spread, halo, persistence, threshold mode and the tracked scene bright; then CPU microseconds per frame in the SNES core (and, of those, the PPU layer walk), the eyes' layer submission and the shadow/glow phase; `gpuwait` is the stall in C3D_FrameBegin for the previous frame's GPU work and `gpu` is the PICA's own busy time per drawn frame (first command-list submission to the last P3D event, stamped by a thread waiting on it) - `gpuwait` only shows what spills past the CPU's frame, `gpu` is the whole; `draws`/`verts` are the draw calls and vertices submitted per frame (every gpu3dsDraw: layers, ghosts, shadows, glow, the blit). `drawR`, `scratch` and `split` are parts of `draw`: the right eye's pass, deciding and building the layer scratch images, and the time inside the mid-frame command list splits. Read the three `us/frame` numbers first: in the field the core is 63-77 % of the frame and the effects 1-4 % |
| `[perf][flush] us/frame calls=N.N fus=N fkb=N \| atlas us=N kb=N \| split=N splitgx=N svcfail=N \| cut draws=N.N kpx=N skip=N.N` | 5 s | per frame of the window: the cache flush calls of the mid-frame submissions (count, time, kilobytes), the tile atlas's dirty range among them, the time inside the mid-frame splits and inside `C3D_FrameSplit` itself, how many flushes fell back from the direct kernel call; then the fill cuts (`source/cover_scissor.h`): draws that ran with a rectangle cut out (hidden layers under an opaque BG, and the wallpaper under the game window), the thousands of pixels those rectangles hold and, of those draws, the ones not made at all because the rectangle was the whole screen (`skip`). The average is over every frame of the window, so one where half the draws were skipped shows half. `cut draws` of 1 (2D) or 2 (3D) a drawn frame with `kpx` near 57 per eye is the wallpaper alone: no BG qualifies as a cover in that scene |
| `[probe][gpu] step N <name>: gpu=N us gpuwait=N us load=N us (N%) draws=N verts=N opaque-tiles=N/N,N/N,N/N,N/N culled=N over-budget=N skipped-draws=N of N` | once per 5 s step while the GPU Cost Probe runs (Settings tab, Performance, with logging on and a ROM loaded) | the GPU cost of each piece of the render, by elimination: 17 steps of 300 frames (the first 60 not counted), each switching one piece off - colour grade, glow, shadows, blur, fade/haze, then all five, then the right eye's pass, then 3D itself, then the BG occlusion cull, then two tile cost steps on plain stereo (step 10 scissors the tile and sprite draws to one pixel: no fragments, so step 6 minus step 10 is their fill; step 11 also draws them without the geometry shader, as plain triangles: step 10 minus step 11 is the geometry shader and its triangle setup, and what is left over the same step with no tiles is the vertex shader; the picture has no tiles for those 10 s), then the baseline without the layer scratch images (step 12, perf-backlog B7: reads against step 0 by `load`, `verts` and `skipped-draws`, not by `gpu`, which starts counting earlier in the frame when the images are on), then the baseline without the cover scissor (step 13: hidden layers are filled under the BG that covers them; step 13 minus step 0 is what the scissor saves, and it only differs where `[perf][flush]` shows `cut draws` above the wallpaper's one or two) and the baseline with the wallpaper filled under the game window (step 14), then the baseline with the cuts made the old way, one draw under the inverted scissor test (step 15: every cut draw under the inverted test, where the baseline skips the draw when nothing is left of the target and uses the plain test when one rectangle is left; in the log of caf0fb4, whose baseline also drew the wallpaper in two passes, this step was 1.15 ms cheaper than the baseline, which is why two passes are gone), then the baseline with the covering layer drawn twice in each eye (step 16: step 16 minus step 0, over twice that layer's tile count, is the whole price of one of its tiles; it only differs where a cover exists) - with every Auto tier held at Full. Subtract a step from the one before it to get that piece's GPU share; `draws`/`verts` per frame say whether a step removed work or only shader cost (the same vertices at a lower `gpu` = the shader got cheaper); `opaque-tiles` is, per BG1-4 on the step's last frame, how many of the 8x8 tiles the PPU walk emitted had no transparent pixel (the bound of what an occlusion cull behind them could save), and `culled` the BG tiles the occlusion and window culls skipped that frame (both eyes, every pass); step 9 draws them again; the dump frame also logs `[probe][walk]` (what each BG walk produced: tiles, opaque, blank, sliced, planes, segment, stencil, windows) and `[probe][occl]` (the coverer verdicts and, per culled section, the span, shifts and kept count); `[probe][gpu] done` closes the run. The first counted frame of the baseline and 3D-off steps also lists each draw call (`[probe][draw] #N vbo= n= shader= target= tex= env= blend= atest= depth= stencil= ghost=`: the vertex list, its vertex count and the render state), which says where a frame's quads come from. `opaque-tiles` and `culled` are averages over the step's drawn frames (a skipped frame draws nothing, so it is left out: in Old mode half the frames are skipped) |
| `[perf][rewind] n=8 busy= failed= freeze= delta(worker)= key= thumb= emu=` | 8 captures | capture cost; `emu` is what the emulation thread paid, the encode runs on the worker |
| `[rewind] capture slow: Nms (…; pre, freeze, begin, thumb, encode …)` | when ≥ 8 ms | where a slow capture's time went |
| `[perf][sram] …` | per autosave | SRAM write cost (async: `queued copy`) |
| `[blur] auto -> light/full/off` | on change | Blur Auto tier decisions |
| `[msu1] …`, `MSU-1 underruns: N` | events / unload | MSU-1 audio health |
| `[msu1] restore: track N pos N status=HH`, `readahead adopt: pos N (flac) (wait Nms, open Nms)`, `readahead seek to N: Nms`, `readahead first data: N bytes at N, N ms after the notify`, `readahead tick late: N ms since the last one ended, which took N ms`, `audio flow: <state> for N ms, now <state> (track, pos, status, volume)` | a restore; the read-ahead thread taking the track; a decoder seek of 50 ms or more; the first decoded block in the ring; a tick 500 ms late or long; what the channel is fed, once it holds for 500 ms | how long the music takes to come back and where the time went. The line's own timestamp is the log's clock; the `ms` inside are the read-ahead's clock, which read 0 on the console up to nightly 25b7809 (the lines after `first data` never came there). A seek of a second or more on a FLAC means the bisection fell back to reading the track from the start (fixed 2026-12-31: `source/vendor/dr_flac.h`, the journal has the case) |

## 3. Profile build

`make 3dsx cia EXTRA_DEFINES=-DPROFILE_LOG` turns every `t3dsTimer` on and
writes the 120-frame breakdown to the log (`[profile] …`: S9xMainLoop,
S9xUpdateScreen, draws, GPU wait, flush, runOneFrame). A field build for
one measurement, never a release: each bucket costs a syscall per call.
Deliverables go to `output/snes9x_3ds_profile.{3dsx,cia}`.

## 4. Sending from the console (issue #80)

A freeze that needs the power button: the next start keeps that session's
log as `debug_<version>_unclean.log` (it lacks the `[log] closed` line) and
the next Send Log carries its last 12 KB first, then deletes it. Its last
`[mark]` line (sleep, wake, the steps into the pause menu) is where the
session stopped.

The marks reach the card through the log's writer thread, so a freeze
that takes that thread along leaves none. The stall watchdog
(`3dsstall.cpp`, verdict in `stall_watch.h`) does not depend on it: a
thread above the main one samples a counter the emulation loop bumps once
a frame and, with the counter still for 2 s, appends to
`debug_<version>_stall.log`:

```
[57.501] [stall] no frame ended for 2 s: main='pause key: drain mixing (waits for the mixer's lock)' #81234 | mixer='msu fill (lock held)' #40112 | msu-ra='sleeping' #5120 | log-writer='waiting for work' #57
```

Each thread's name is the step it last entered and `#n` counts its steps:
the follow-up line a second later (`still stalled`) shows which threads
still moved. `frames run again` closes a stall that ended by itself. The
watch runs from the emulation loop to the pause menu's backdrop and is off
during sleep and HOME. Send Log carries the file's last 3 KB ahead of
everything else and deletes it. `-DPROBE_STALL_AT=<frame>` holds the main
thread 5 s at that frame to exercise it in Azahar.

With `sd:/3ds/snes9x_3ds/github.env` present and complete, the Emulation
tab shows **Send Log to GitHub** and **Send Crash Dump to GitHub** under
Enable Logging. The file (`github.env.example` in the repo root):

```
GITHUB_TOKEN=github_pat_...
GITHUB_COMMENTS_URL=https://api.github.com/repos/<owner>/<repo>/issues/<n>/comments
```

Use a fine-grained personal access token limited to Issues (read/write)
on that one repository: the console does not verify the server
certificate (issue #82), so the token's reach is the safety margin.

Each send is one issue comment: a header (emulator version and sha,
console model, clock mode New 804 MHz + L2 / Old 268 MHz, date), then the
payload in a code block. The log is the current session's, flushed first,
its last 60 KB cut at a line start (GitHub caps a comment at 65536
characters). The crash dump is the newest `*.dmp` in `sd:/luma/dumps/arm11`
by modification time, base64-encoded. The post runs on a worker thread
behind a dialog; the result shows the comment URL or the HTTP status.
Code: `github_env.h`, `github_report.h` (pure, tested), `3dsgithub.cpp`,
`update3dsNetPostJson` in `3dsupdatenet`.

Without the file, or before the token exists, the homebrew ftpd exposes
the SD over Wi-Fi: `curl ftp://<console-ip>:5000/3ds/snes9x_3ds/debug_v2.4_session.log`.

## 5. Azahar probes (developer machine)

`tools/azahar-validate/validate.py run <scene> [--fbdump] [--dsx <build>]`
boots a scene (ROM + optional savestate) in Azahar and reads the session
log. Probe builds (`EXTRA_DEFINES`, all `#ifdef`, never in a release):

| define | effect |
|---|---|
| `PROBE_FORCE_SLIDER` | 3D slider forced on |
| `PROBE_FBDUMP` | the emulator saves its own top screen at frame 600 (and does a savestate round trip) |
| `PROBE_FBDUMP_EVERY=N` | dumps frames 120..720 every N (needs `PROBE_FBDUMP`) |
| `PROBE_SYNCDRAW` | every frame waits for its own GPU work (`C3D_FRAME_SYNCDRAW`); use it on both sides of an A/B when the scene has Glow Persistence, or two builds with different CPU timing differ by a few levels in the halos |
| `PROBE_HOLD_DOWN` | holds D-pad Down for frames 120–599 (needs `PROBE_FBDUMP`) |
| `PROBE_HOLD_KEY=KEY_X` | holds any libctru key mask for frames 120–599 (needs `PROBE_FBDUMP`); `KEY_DRIGHT` walks a character to look for trails (scenes `mmx3-walk-*`) |
| `PROBE_INIDISP_LOG` | $2100 writes, black sections, segments, window registers, CGRAM per frame |
| `PROBE_NO_MSU_BLANK_HACK` | MSU-1 forced-blank suppression off |
| `PROBE_DMA_PERF` | DMA cost per class per 60 frames, section renders inside DMA |
| `PROBE_SECTION_LOG` | what triggers each section render and its phases; Mode 7 dirty chars |
| `PROBE_GITHUB_SEND` | posts the log at frame 300, the dump at 360 and the screenshot (both eyes) at 420 (point `github.env` at `tools/github-screens/recv.py`) |
| `PROBE_SHADOW_LOG` | drop shadows: used rows, depth gauges, BG planes and sections per target at frames 598-600 (needs `PROBE_FBDUMP`) |
| `PROBE_GPU_STEP=N` | the frame is drawn with GPU Cost Probe step N's mask from boot (to capture what a step draws; Azahar's timings mean nothing) |

Azahar's `svcGetSystemTick` derives from emulated cycles: `[perf]` numbers
are deterministic per scene, an exact A/B without noise (one svc costs
~0.7 µs emulated, so per-byte timers inflate what they measure). The
Makefile does not track `EXTRA_DEFINES`: remove `build/{3dsimpl,dma,gfxhw,ppu,gfx}.o`
when the define set changes, or the probe silently stays out.

Frame dumps are compared pixel for pixel against a baseline build (the
last release) on a fixed scene set: Mario Kart race and boot, MMX3 pillar,
Zelda MSU transition. A savestate scene does not cover boot-time state
transitions (the Nintendo-logo regression of 2026-09-26 only showed on
`smk-boot`).

## Screenshots from the console

"Send Screenshot to GitHub" (Emulation tab, needs `github.env`) redraws the
paused frame undimmed into both top-screen framebuffers (the 3D editor's
preview path), encodes each eye to PNG in memory (libpng, 400x240 RGB,
~70 KB) and posts one comment per eye, as base64 in a ```base64 block,
split into `(part i/n)` comments when the base64 passes ~57000 chars.
With 3D off only the left eye goes. Reassemble on the Mac with:

```bash
python3 tools/github-screens/fetch.py --issue 80 --out shots      # from the issue
python3 tools/github-screens/fetch.py --dir recv --out shots      # from recv.py's folder
```

`tools/github-screens/recv.py --port 8765` stands in for GitHub's endpoint
for the `PROBE_GITHUB_SEND` build (set `GITHUB_COMMENTS_URL` in the
Azahar SD's `github.env` to `http://<mac-ip>:8765/...`).
