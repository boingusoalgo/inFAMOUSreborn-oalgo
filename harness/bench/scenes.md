# Benchmark scenes

Three scenes, fixed for the whole rebuild, so every number is comparable. Fill this in once, keep
the saves, and do not change a scene later: add a new one instead.

| Scene | `-Scene` | Save | Start position and what to do during the run |
|---|---|---|---|
| City traversal | `city` | _slot / file_ | _where Cole stands; route to follow (e.g. run along the road, no fighting)_ |
| Fight | `fight` | _slot / file_ | _where; which enemies; keep using the same powers_ |
| Cutscene | `cutscene` | _slot / file_ | _which cutscene; press nothing_ |

Why these three: traversal stresses streaming and the renderer (many draws, vertex conversion),
fights stress game logic and SPU jobs (animation, physics, effects), and a cutscene is a repeatable
sequence with no input, which makes it the least noisy of the three.

Tips for steady numbers

- Same Windows power plan, nothing else running, laptop on mains power.
- Let the game warm up once after a fresh build (shader cache) before the first measured run.
- `-Repeat 3` or more; the table shows the spread, and a change smaller than it is noise.
- Record the PC once in `bench-results\sysinfo_*.json` (the runner does this) and keep the folder.

## Reference numbers

The only published measurement of the current port is in the top-level README: i5-9400 (6 cores,
6 threads), no frame limiter, 50.2 fps average before and 54.2 fps after the low-core width change,
p99 25.4 -> 24.0 ms. The PS3 version targets 30 fps (with drops in heavy scenes).
