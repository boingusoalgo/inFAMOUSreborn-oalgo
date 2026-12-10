# Rebuild harness (track A: baseline and oracle)

The rebuild replaces the PPU and SPU translators, the scheduler and the renderer. The current port
stays as it is and becomes the reference: every new piece is measured against its frame budget and
checked against its behaviour, job by job. This folder holds the tools for both.

| Part | What it does | Runs where |
|---|---|---|
| `bench/` | Fixed-scene benchmark runs of the installed game, log parser, frame budget table | Windows PC with the game |
| `capture/` | The capture file format, `capdiff.py`, `capinfo.py`, the capture-build script | Format tools anywhere; capture on Windows |
| `spujob/` | Record one SPU job's inputs and effects, replay it against other code, the replay gate | Engine is plain C; gate on Windows |
| `tests/` | Tests that need no game: `python harness/tests/test_harness.py` | Anywhere with Python and a C compiler |

Nothing here changes the normal game build. The capture hooks in `ps3recomp/` are compiled only
with `-DPORT_CAPTURE=ON`, into a separate `build-capture` folder.

## Getting it into your install

Setup installs a full source tree. Either use a clone of this branch as the install (run the installer
from the clone, see the top-level README "Building manually"), or copy the harness into the install:

```bat
powershell -ExecutionPolicy Bypass -File harness\install_into.ps1 -Install "C:\Games\inFamous"
```

Add `-CaptureSources` for the capture build (step 2). It refuses to overwrite install files that are
newer than the version these changes were made on.

## 1. Baseline: the frame budget

Pick three scenes and keep them fixed for the whole rebuild (see `bench/scenes.md`): a city
traversal, a fight, and standing idle. The game has one manual save, so copy the save folder into
`bench-saves\<scene>` after saving at each scene's start; the runner starts every run from a
fresh copy of it and loads the manual save in it, never the autosave (see `bench\scenes.md`).

```bat
cd C:\Games\inFamous
powershell -ExecutionPolicy Bypass -File harness\bench\run_bench.ps1 -Scene city  -Label old
powershell -ExecutionPolicy Bypass -File harness\bench\run_bench.ps1 -Scene fight -Label old
powershell -ExecutionPolicy Bypass -File harness\bench\run_bench.ps1 -Scene idle -Label old
```

Each command runs the scene three times (`-Repeat`): it starts the game, you load the save and press
Enter, it waits 20 s, measures 120 s and closes the game. For the run it sets V-Sync off, no frame
cap, no frame generation and 720p (`-ResScale 1`, so the GPU is not the limit), and puts your
settings.ini back afterwards. Results go to `bench-results\` with the log, the settings used and a
description of the PC (CPU, GPU, RAM, Windows, power plan, exe hash).

Run each scene once more with `-Profile breakdown` for the per-subsystem profilers (SPU lanes,
GPU passes, main-thread hot spots). Those cost a few percent, so their frame rates are only
compared with other breakdown runs.

`-Affinity <hex mask>` limits the game to some CPUs (the plan's 4, 6 and 8 CPU runs, e.g. `0xF`, `0x3F`, `0xFF`).

### Unattended: every scene, nobody at the PC

```bat
powershell -ExecutionPolicy Bypass -File harness\bench\run_bench_all.ps1 -Label new -Exe infamous-recomp\build-new\inFamousRecomp.exe -CompareTo old
```

This runs `run_bench.ps1 -Unattended` for each scene (`-Scenes city,fight,idle`, `-Repeat 3`, add
`-Breakdown` for one breakdown run per scene). Per run it answers the boot dialog through `PAD_FILE`,
waits until Cole is back on the scene's start spot, then warms up, measures and closes the game. A
build with this branch's trainer restores the spot by itself (`TRAINER_POS_AUTO`, no focus needed);
an older build gets F9 pressed in its window, which briefly takes the focus. A run that does not
reach the scene in `-ReadyTimeout` s (300), whose log stops for `-HangSeconds` (60) or whose game
exits early is closed and tried again (`-Retries`, 2); its folder stays as `*_failedN_r*` with the
reason in `run.json`. The PC is kept awake meanwhile. A run takes about 3 minutes, so the default
batch takes about half an hour. The report is `bench-results\batch_<date>_<label>.md`, with the
budget table per scene and, with `-CompareTo`, the table against the newest runs of that label.
The exit code is 0 only if every run completed, so a scheduled task can tell.

Each scene's part is played by `bench\scenes\<scene>.start.txt`: the fight starts the mission and
fires lightning for the whole run, idle turns to the city centre, city walks a route recorded once
with `run_bench.ps1 -Scene city -RecordRoute` (see `bench\scenes.md`). The city walk and God Mode
need a build with this branch's trainer (`TRAINER_POS_LOG`, `TRAINER_GOD`), so compare city only
between builds that have it. `-Screenshots 10` keeps a picture every 10 s of each run.

You can keep using the PC while it runs. Unattended runs start the game behind your windows without
taking the focus, its keyboard and mouse only reach the game while it has the focus, the scripted
input (PAD_FILE) and the screenshots (the window draws itself, PrintWindow) work while it is covered,
and Windows' background throttling is switched off for the game process. `-Foreground` brings back
the old way (game window pulled to the front). Your own load still shows up in the numbers: each
`run.json` has `user_active_pct` (share of the measuring with keyboard or mouse input in the last
2 s) and `game_focused_pct`, and the runner prints a note above 5%. Builds without TRAINER_POS_AUTO
still need the F9 fallback, which takes the focus.

The table, for one set or old against new:

```bat
python harness\bench\budget.py --a bench-results\*_old_city_r* --label-a old
python harness\bench\budget.py --a bench-results\*_old_city_r* --b bench-results\*_new_city_r* --label-a old --label-b new
```

| Row | Source |
|---|---|
| fps, frame time, p99, 1% and 0.1% lows | `[FRAMEPCT]` (PS3_TELEM=1) |
| SPU job wait | `tw(all)`: PPU threads waiting for SPU tasks |
| RSX fence wait | `[RFBOUND]` (RFBOUND=1): main thread waiting for the FIFO and render threads |
| Main-thread guest code | derived: frame time minus the two waits |
| Render CPU, GPU, FIFO waiting on render | `[FRAMEPCT]` |
| Main-bound / RSX-bound frames | `[RFBOUND]` classes |
| SPU lane busy | `[LANEPROF]` (breakdown profile) |

With repeats, each cell shows mean ± standard deviation, and the comparison column says when a
difference is within noise.

## 2. Captures and the replay gate

Build the capture build once (it compiles the same code as Setup, so it takes as long):

```bat
rem from your clone of this branch (skip if the clone is your install)
powershell -ExecutionPolicy Bypass -File harness\install_into.ps1 -Install "C:\Games\inFamous" -CaptureSources
rem then in the install
cd C:\Games\inFamous
harness\capture\build_capture.cmd
```

Record SPU jobs (and one guest-memory snapshot) while playing a scene:

```bat
powershell -ExecutionPolicy Bypass -File harness\bench\run_bench.ps1 -Scene city -Label capture -Profile capture -Repeat 1 -Exe infamous-recomp\build-capture\inFamousRecomp.exe
```

Captures land in `infamous-recomp\captures\` (`PS3CAP_DIR`). `profiles\capture.env` sets how many:
200 jobs, one in 7, after the first 20,000 (past the loading screens). `PS3CAP_SPU_OVL=205,218`
limits it to some job modules.

The gate: replay every captured job twice on the old code and compare with what the live game did.

```bat
python harness\spujob\replay_check.py --install . --exe infamous-recomp\build-capture\inFamousRecomp.exe --captures infamous-recomp\captures
```

It prints PASS or FAIL per job and writes `replay_report.json`. A job passes when its replay
returned to the policy module, read nothing the capture does not hold, matched the live run
(registers, local store, every guest byte written, mailbox writes) and matched itself on the second
replay. `capdiff.py` shows the details of any one pair:

```bat
python harness\capture\capdiff.py infamous-recomp\captures\job_0021007_ovl205_w2.ps3cap infamous-recomp\captures\job_0021007_ovl205_w2.result1.ps3cap
```

The new SPU translator gets the same treatment: its runner loads the same captures with
`spujob/spu_jobcap.c`, and `replay_check.py --results-only` (or `capdiff.py`) compares its results
with the old code's.

### How a job capture works

The policy module enters a job with `bisl` into the job code buffer. The capture build notes the
first dispatch into job code at that host call depth, snapshots the 128 registers and the local
store, then logs everything the job exchanges with the outside: each DMA GET and PUT with its
bytes, each lock-line atomic with its result, and each read or write of a channel whose value comes
from outside the SPU (mailboxes, signals, decrementer, event status). When the call drains back to
its return address, it writes the end state. Replay serves the job's reads from that log, so a job
replays on its own, with no game running and no other threads. Format: `capture/FORMAT.md`.

## Status

Tested here (Linux, no game): the capture format, the record and replay engine against a fake job
(including a contended atomic, a changed job and a read outside the capture), the replay gate, the
log parser against lines printed with the port's own formats, and the budget table. The capture
hooks compile with gcc and clang on Linux, with and without `PS3CAP`.

Not run yet: anything on Windows. The first capture-build run may need fixes. Things to watch:

- A job that yields to the policy module and resumes later is not a single call, so it is dropped
  (`[PS3CAP] job N dropped` in the log).
- `[PS3CAP] replay ... DID NOT RETURN` or divergences on many jobs means a hook misses a path; the
  result's `EVTS` and `capdiff.py` show where the replay left the recording.
- The memory snapshot is taken on the thread that requests the flip while SPU threads keep running,
  so it is close to, not exactly, a frame-start state.
- RSX command capture (the renderer track's oracle) is not here yet: the container reserves the
  `RSXF`/`RSXS` chunks for it.
