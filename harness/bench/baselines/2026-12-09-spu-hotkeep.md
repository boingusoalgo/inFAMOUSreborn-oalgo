# SPU job wait: lean mode keeps the hot poll on 16 CPUs (2026-12-09)

PC: Ryzen 7 9800X3D (8 cores, 16 logical CPUs), RTX 4090, 1280x720 window, uncapped.
Reference `ppuhot`: the PPU HOT build. `hotkeep`: the same build with V247A_HOTKEEP (this change).
Unattended runner, `run_variants.ps1`, 5 interleaved rounds, timing profile. No late audio holes in any run.

## What the wait is

The "SPU job wait" (about 6 ms of every frame) is the main thread waiting on two job lists, about
half each: w6 (world culling, `func_0041FC38`) and w2 (the batch job list, the per-item poll in
`func_00287058`, shown as w16). In both, most of the wait is a stretch where one lane runs a chain
of short jobs (10 to 100 us each) one after another; only later do all five lanes have work.
With 16 logical CPUs the game picks lean mode by itself (fewer than V241A_LEAN_CPUS = 17), and lean
turned the hot-poll spin of those lanes off, so the lane napped between jobs and every job in the
chain paid a wake-up. The main thread itself sleeps in the wait (70% of its in-wait samples are in
WaitOnAddress), so nothing is gained on that side.

Screening on the city scene (2 rounds each, fps / SPU job wait per frame):

| Setting | fps | wait (ms) |
|---|---|---|
| lean as it was | 84.1 | 6.31 |
| lean off (V241A_LEAN=0) | 95.3 | 4.21 |
| lean without 04, hot poll back (V241A_LEAN_BITS=3B) | 93.8 | 4.25 |
| lean without 08, lane-pool spin back (37) | 84.4 | 6.22 |
| lean without 20, spinning task waits (1F) | 84.5 | 6.19 |
| lean without 01, long kernel spin (3E) | 86.8 | 6.10 |
| V242A_AUDKEEP=0 | 87.3 | 6.10 |
| V242A_SERIAL=1 | 84.5 | 6.06 |
| V242A_WIDTH_THREADS=3 | 71.4 | 8.71 |
| V242A_LLSPIN=1 | 84.8 | 6.28 |

The hot poll is the whole difference, so lean now keeps it from 16 CPUs up and keeps its other
components. `V247A_HOTKEEP=0` gives the old behaviour; `V247A_HOTKEEP_CPUS` moves the threshold.

## Result, 5 runs per scene

## city: ppuhot against hotkeep

| Metric | ppuhot | hotkeep | B vs A |
|---|---|---|---|
| Average fps | 83.8 ± 2.2 | 91.8 ± 4.8 | +9.6% better |
| Frame time (ms) | 11.95 ± 0.32 | 10.91 ± 0.61 | -8.6% better |
| p99 frame time (ms) | 15.9 ± 1.0 | 15.2 ± 1.0 | -4.6% (within noise) |
| 1% low (fps) | 57.7 ± 4.4 | 59.8 ± 3.3 | +3.6% (within noise) |
| 0.1% low (fps) | 53.8 ± 4.9 | 54.6 ± 2.8 | +1.5% (within noise) |
| Main-thread guest code, derived (ms) | 5.61 ± 0.32 | 5.68 ± 0.43 | +1.1% (within noise) |
| SPU job wait, all PPU threads (ms) | 6.16 ± 0.18 | 4.38 ± 0.22 | -28.9% better |
| RSX fence wait, main thread (ms) | 0.18 ± 0.10 | 0.86 ± 0.14 | +389.1% worse |
| Render thread CPU (ms) | 5.65 ± 0.42 | 6.25 ± 0.68 | +10.6% (within noise) |
| GPU (ms) | 0.01 ± 0.00 | 0.01 ± 0.00 | +0.6% (within noise) |
| FIFO thread waiting on render (ms) | 0.00 ± 0.00 | 0.00 ± 0.00 | +14.5% (within noise) |
| Frames bound by the main thread (%) | 86 ± 9 | 45 ± 5 | -48.2% worse |
| Frames bound by RSX side (%) | 14 ± 9 | 55 ± 5 | +304.4% better |

ppuhot: 5 run(s), scene city, 170 windows of 300 frames
hotkeep: 5 run(s), scene city, 187 windows of 300 frames

## fight: ppuhot against hotkeep

| Metric | ppuhot | hotkeep | B vs A |
|---|---|---|---|
| Average fps | 92.5 ± 3.2 | 108.7 ± 5.3 | +17.5% better |
| Frame time (ms) | 10.82 ± 0.39 | 9.22 ± 0.48 | -14.8% better |
| p99 frame time (ms) | 14.1 ± 0.6 | 12.7 ± 0.8 | -9.8% (within noise) |
| 1% low (fps) | 64.5 ± 3.5 | 71.0 ± 4.1 | +10.0% (within noise) |
| 0.1% low (fps) | 61.0 ± 4.0 | 66.1 ± 3.8 | +8.4% (within noise) |
| Main-thread guest code, derived (ms) | 5.19 ± 0.33 | 5.43 ± 0.41 | +4.8% (within noise) |
| SPU job wait, all PPU threads (ms) | 5.62 ± 0.07 | 3.56 ± 0.13 | -36.7% better |
| RSX fence wait, main thread (ms) | 0.02 ± 0.01 | 0.23 ± 0.03 | +1012.5% worse |
| Render thread CPU (ms) | 4.09 ± 0.38 | 4.71 ± 0.43 | +15.2% (within noise) |
| GPU (ms) | 0.01 ± 0.00 | 0.01 ± 0.00 | +0.5% (within noise) |
| FIFO thread waiting on render (ms) | 0.00 ± 0.00 | 0.00 ± 0.00 | +43.3% (within noise) |
| Frames bound by the main thread (%) | 99 ± 1 | 86 ± 2 | -13.4% worse |
| Frames bound by RSX side (%) | 1 ± 1 | 14 ± 2 | +1022.9% better |

ppuhot: 5 run(s), scene fight, 182 windows of 300 frames
hotkeep: 5 run(s), scene fight, 214 windows of 300 frames

## idle: ppuhot against hotkeep

| Metric | ppuhot | hotkeep | B vs A |
|---|---|---|---|
| Average fps | 86.2 ± 3.9 | 88.4 ± 5.4 | +2.6% (within noise) |
| Frame time (ms) | 11.62 ± 0.52 | 11.35 ± 0.75 | -2.3% (within noise) |
| p99 frame time (ms) | 14.0 ± 0.5 | 14.0 ± 1.1 | -0.2% (within noise) |
| 1% low (fps) | 67.0 ± 2.7 | 66.1 ± 4.0 | -1.4% (within noise) |
| 0.1% low (fps) | 63.7 ± 3.0 | 62.0 ± 3.6 | -2.8% (within noise) |
| Main-thread guest code, derived (ms) | 5.17 ± 0.21 | 5.28 ± 0.46 | +1.9% (within noise) |
| SPU job wait, all PPU threads (ms) | 6.37 ± 0.55 | 4.51 ± 0.19 | -29.2% better |
| RSX fence wait, main thread (ms) | 0.08 ± 0.07 | 1.57 ± 0.20 | +1817.0% worse |
| Render thread CPU (ms) | 5.63 ± 0.49 | 6.64 ± 0.75 | +17.9% (within noise) |
| GPU (ms) | 0.01 ± 0.00 | 0.01 ± 0.00 | +0.0% |
| FIFO thread waiting on render (ms) | 0.00 ± 0.00 | 0.00 ± 0.00 |  |
| Frames bound by the main thread (%) | 95 ± 5 | 3 ± 2 | -96.8% worse |
| Frames bound by RSX side (%) | 5 ± 5 | 97 ± 2 | +1664.3% better |

ppuhot: 5 run(s), scene idle, 174 windows of 300 frames
hotkeep: 5 run(s), scene idle, 178 windows of 300 frames

## Notes

- With the wait shorter, the idle and city scenes are now mostly bound by the RSX side (render
  thread), which is why idle gains little. Render thread CPU per frame rose by about 0.6 to 1 ms:
  the spinning lanes share cores with it.
- Not measured: CPU use. The hot poll spins lanes of w2, w6 and w9, so it costs CPU that lean was
  saving. On PCs with fewer than 16 logical CPUs nothing changes.
- A runner fix came out of this: a game window that is not in the foreground was held to a flat
  30 fps by the graphics driver. The runner now brings the window to the front and records
  `game_foreground` in run.json.
