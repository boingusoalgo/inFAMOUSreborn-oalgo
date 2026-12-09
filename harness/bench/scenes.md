# Benchmark scenes

Three scenes, fixed for the whole rebuild, so every number is comparable. Fill this in once, keep
the saves, and do not change a scene later: add a new one instead.

| Scene | `-Scene` | Save | Start position and what to do during the run |
|---|---|---|---|
| City traversal | `city` | _slot / file_ | _where Cole stands; route to follow (e.g. run along the road, no fighting)_ |
| Fight | `fight` | _slot / file_ | _where; which enemies; keep using the same powers_ |
| Idle | `idle` | _slot / file_ | _rooftop over a busy street; no input for the whole run_ |

Why these three: traversal stresses streaming and the renderer (many draws, vertex conversion),
fights stress game logic and SPU jobs (animation, physics, effects), and idle has no input at all,
which makes it the least noisy of the three. (The plan said "cutscene"; most of the game's story
scenes are videos and the in-engine ones are too short for a 2.5 minute run.)

## Keeping one save per scene

The game keeps one manual save (`BLES00000_INFAMOUS_1`) and one autosave (`BLES00000_INFAMOUS_0`,
subtitle "(Autosave) ...") and at boot resumes from the first save in the list it is given. Keep a
copy of the save folder per scene and the runner uses it:

1. Get to the scene's start, face the way the run starts, and press **F7** (trainer: Save Position).
   It writes `infamous-recomp\trainer-position.txt`.
2. Save from the pause menu (overwrite is fine).
3. Close the game, then copy `infamous-recomp\gamedata\dev_hdd0\home\00000001\savedata` from the
   install to `bench-saves\<scene>` in the install (e.g. `bench-saves\city\`), and copy
   `infamous-recomp\trainer-position.txt` to `bench-saves\<scene>\position.txt`.
4. Repeat for the next scene.

The game does not save where Cole stands: every load starts at the same spawn point. During a run,
after the save has loaded press **F9** (Restore Position): Cole is put back on the saved spot and held
there for 3 seconds while the area streams in. Then press Enter in the runner. The game log shows
`[TRAINER] restore position: 60 frames after release Cole is N cm from the saved spot`; a small N
means it held. Both keys are also on the F10 trainer page under Movement.

With `-Unattended` (and `run_bench_all.ps1`) nobody presses anything: the runner sets
`TRAINER_POS_AUTO=240`, so once Cole has been loaded for 240 frames the trainer restores the spot
itself, checks it 60 frames after the release and tries again (up to 3 times) when he is more than
1.5 m off. The log shows `[TRAINER] auto restore position: done` when it held. Builds from before
this option get F9 pressed in the game window by the runner instead.

### What each scene does when nobody is there

`scenes\<scene>.start.txt` (or `bench-saves\<scene>\start.txt`, which wins) says what a player would
do; the keys are listed in `run_bench.ps1` above `Start-SceneAction`. With `-Screenshots 10` every
run keeps a picture every 10 s in `shots\`, to check it did the right thing.

| Scene | Unattended | By hand |
|---|---|---|
| fight | steps up to the quest giver, presses E (Start Mission); once the combat music plays, aims and fires the standard lightning attack in a slow sweep for the whole run. Cars blow up and Reapers die; Cole dies about every 20 s and the fight restarts at its checkpoint | blow up the parking-lot cars, kill 3 Reapers, let Cole die, repeat |
| idle | turns Cole and the camera round to face the city centre, then no input | the same |
| city | walks the recorded route (`follow=route.txt`) there and back for the whole run with God Mode on (`TRAINER_GOD=1`), steering from Cole's position (`TRAINER_POS_LOG`) | follow the dotted yellow line to the end of the road, turn round, walk back |

The stick timings depend on the camera's turn speed, so check the screenshots after changing them.

**Recording the city route** (once, at the PC, with a build that has this branch's trainer):

```bat
powershell -ExecutionPolicy Bypass -File harness\bench\run_bench.ps1 -Scene city -RecordRoute -Exe <that build's exe>
```

It starts the game on the scene's start spot; walk the route one way (turn round, follow the yellow
line, cross the intersection, on to the end of the road), go back to the window and press Enter.
The route goes to `bench-saves\city\route.txt`. Unattended runs then steer Cole along it, turn round at
each end and keep going. He walks into cars now and then; after 2 s without moving he steps aside.

`run_bench.ps1 -Scene city` then starts every run from a fresh copy of `bench-saves\city` (through
`SAVEDATA_ROOT`), so autosaves during a run change nothing and your own save is never touched. It
also loads the manual save, not the autosave: it picks the newest save in the folder whose subtitle
does not start with "(Autosave)" and passes it as `SAVEDATA_FIRST`, which puts it first in the list.
`-SaveName BLES00000_INFAMOUS_1` names it yourself. The runner prints the save it chose, and the
game log shows the list as `[cellSaveData] list[0] '...'  <- first`.

Tips for steady numbers

- Same Windows power plan, nothing else running, laptop on mains power.
- Let the game warm up once after a fresh build (shader cache) before the first measured run.
- `-Repeat 3` or more; the table shows the spread, and a change smaller than it is noise.
- Record the PC once in `bench-results\sysinfo_*.json` (the runner does this) and keep the folder.

## Reference numbers

The only published measurement of the current port is in the top-level README: i5-9400 (6 cores,
6 threads), no frame limiter, 50.2 fps average before and 54.2 fps after the low-core width change,
p99 25.4 -> 24.0 ms. The PS3 version targets 30 fps (with drops in heavy scenes).
