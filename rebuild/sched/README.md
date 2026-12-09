# sched: sleeping job scheduler

`sched2.h` / `sched2.c` / `sched2_os.h`. Not wired into the game yet.

## What it replaces

The old port's SPURS kernel threads, their lane workers and the PPU threads that wait on them
learn about new and finished work by looking again. Either they spin (the profile shows one
kernel lane polling about 350,000 times a second, a full core) or they nap a fixed time between
looks (up to 250 us added to a hand-off). `cellSpurs.c` carries a long history of knobs that trade
one for the other per thread and per machine size.

Here nobody looks again. A lane with nothing to do sleeps on an event count; whoever makes work
visible wakes it. A thread waiting for jobs sleeps on a second event count; whoever finishes a
job wakes it. A short spin (default 20 us) before sleeping covers bursts, so jobs that arrive
close together do not pay a sleep and wake each.

## Pieces

* **Event count** (`sched2_ec`): "sleep unless something happened since I looked". The waiter
  registers, looks once more, then sleeps on the epoch word; a notify bumps the epoch and wakes
  sleepers only if there are any. A notify that lands after the waiter registered always ends
  the wait, so wake-ups cannot be lost. When nobody sleeps, a notify is one atomic add and one
  load. Built on futex (Linux) and `WaitOnAddress` (Windows).
* **Lane pool** (`sched2_pool`): N threads that call a poll function, "one pass: is there work
  for this lane, and if so do it", and sleep between kicks. `sched2_pool_kick()` says work may
  have appeared; `sched2_pool_done()` says something finished; `sched2_pool_wait(pred)` sleeps
  until a condition over finished work holds.
* **Backstop**: a lane also wakes every 2 ms (configurable, can be off) and polls anyway. If it
  finds work then, a kick was missing somewhere; that is counted in `backstop_finds`. The number
  should be 0 and is the tool for finding hand-off sites that were not hooked.

The poll function is deliberately the unit: the guest's job lists and SPURS structures stay in
guest memory exactly as the game writes them, and one pass of workload selection for a lane goes
into the poll function unchanged. The scheduler changes how lanes wait, not what they run.

## Hooking it into the game (not done here)

1. Poll function: the body of one pass of the SPURS kernel loop in
   `ps3recomp/libs/spurs/cellSpurs.c` (the loop that today spins or naps between passes), per lane.
2. Kicks: every HLE call that makes a workload ready (job chain kick/run, ready-count changes,
   taskset and event-flag signals), and the PUTLLC path when a guest thread updates a SPURS
   ready count directly. The backstop counter will name any that are missed.
3. Done: job and job-list completion, where the lane cursors that the game's main thread polls
   are advanced.
4. Waits: the game thread's wait loop on those cursors (the `func_0041FC38` / `func_0041D028`
   poll loop) becomes `sched2_pool_wait` with the same condition.

Step 4 changes guest-visible timing least if the condition is kept identical; steps 1 to 3 can be
done first with the old wait left alone.

## Tests

```
cc -O2 -pthread -Irebuild/sched rebuild/sched/tests/sched_test.c rebuild/sched/sched2.c -o sched_test && ./sched_test
```

* 600,000 items from 3 producers through 1, 3 and 6 lanes with the backstop off, so one lost
  wake-up would hang the run: all taken, including a run with over 100,000 sleep/wake cycles.
* 4 threads in `sched2_pool_wait` are all released.
* 6 idle lanes for half a second use 0.0001 s of CPU.
* Work added without a kick is found by the backstop and counted.
* A pool is destroyed while its lanes sleep.

Run on Linux only. The Windows side (`WaitOnAddress`, `CreateThread`) is written and passes a
syntax check for `x86_64-pc-windows-msvc`, but has not been built or run on Windows.

## Benchmark

```
cc -O2 -pthread -Irebuild/sched rebuild/sched/bench/sched_bench.c rebuild/sched/sched2.c -o sched_bench && ./sched_bench
```

A frame-shaped model: each frame the main thread hands out a burst of jobs, waits for all of
them, then is busy until the next frame. Same lanes and jobs, three ways of waiting. On a 4-core
VM (3 lanes plus the main thread):

| 12 jobs of 100 us, floor 400 us | burst median | burst mean | CPU used |
|---|---|---|---|
| spin | 404 us | 509 us | 3.93 cores |
| nap 250 us | 750 us | 834 us | 1.28 cores |
| sleep (this) | 613 us | 688 us | 1.24 cores |

| 6 jobs of 50 us, floor 100 us | burst median | burst mean | CPU used |
|---|---|---|---|
| spin | 102 us | 129 us | 3.96 cores |
| nap 250 us | 404 us | 487 us | 1.15 cores |
| sleep (this) | 253 us | 295 us | 1.09 cores |

Read it as: sleeping costs the same CPU as napping and gets work started sooner, and it frees the
cores that spinning burns. It does not beat spinning on latency. The gap to spinning here, about
150 to 200 us per burst, is this VM's thread wake-up time; on the game PC a wake is expected to
be several times faster, but that has to be measured there. Whether the game gets faster depends
on whether its main thread is short of cores or short of time: the profile says the spinning
kernel lane is rarely on the critical path, so expect smoother frames and lower CPU use before
expecting more fps.
