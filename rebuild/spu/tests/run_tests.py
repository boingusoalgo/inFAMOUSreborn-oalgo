#!/usr/bin/env python3
"""Run the SPU translator's tests on the game's own SPU code.

usage: run_tests.py --jobmods DIR [--images DIR] [--work DIR] [--rounds N] [--jobs N] [--native]

  --jobmods  folder of job module blobs (*.bin), as the old port keeps them
  --images   folder with the SPU ELFs (*.elf) and pm_wwsjob.raw (policy module, loaded at 0xA00)

The game's code is not in this repository; point these at an installed copy.

 t1  every distinct instruction word found in the inputs, six random states each: the old port's
     interpreter (ps3recomp/runtime/spu/spu_interp.c) against the new one.
 t2  every image: translated with --budget, random states and entry points, the translated code
     against the new interpreter for the same number of instructions (registers, local store,
     pc, exit reason, channel traffic).
"""
import argparse, concurrent.futures as cf, glob, os, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
SPU = os.path.dirname(HERE)
REPO = os.path.dirname(os.path.dirname(SPU))
OLD_RT = os.path.join(REPO, "ps3recomp", "runtime", "spu")
sys.path.insert(0, SPU)
import build  # noqa: E402

RT = [os.path.join(SPU, "rt", f) for f in ("spu2_interp.c", "spu2_rt.c", "spu2_dp.c")]


def sh(cmd):
    r = subprocess.run(cmd, capture_output=True, text=True)
    return r.returncode, (r.stdout + r.stderr).strip()


def t2_one(cc, fl, bc, work, name, path, kind, rounds):
    ll, _ = build.translate(name, path, kind, work, budget=True)
    obj = build.compile_ll(cc, ll, bc, fl)
    exe = os.path.join(work, "t2_" + name)
    rc, out = sh([cc, "-O2", *fl, "-frounding-math", f"-DIMAGE={name}_image", "-o", exe,
                  os.path.join(HERE, "t2_xlate_vs_interp.c"), *RT, obj])
    if rc:
        return name, False, out
    args = ["-", "0"] if kind == "elf" else [path, kind.split("@")[1] if "@" in kind else "0x4000"]
    rc, out = sh([exe, *args, str(rounds)])
    last = out.splitlines()[-1] if out else ""
    return name, rc == 0 and " 0 differ" in last, last


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--jobmods", required=True)
    ap.add_argument("--images")
    ap.add_argument("--work", default="/tmp/spu2_tests")
    ap.add_argument("--cc", default="clang")
    ap.add_argument("--rounds", type=int, default=4000)
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 2)
    ap.add_argument("--native", action="store_true")
    ap.add_argument("--any-compiler", action="store_true")
    a = ap.parse_args()
    build.check_compiler(a.cc, a.any_compiler)
    os.makedirs(a.work, exist_ok=True)
    fl = build.flags(a.native)
    bc = build.build_sem(a.cc, a.work, fl)

    images = [(os.path.splitext(os.path.basename(p))[0], p, "jobmod") for p in sorted(glob.glob(os.path.join(a.jobmods, "*.bin")))]
    files = [p for _, p, _ in images]
    if a.images:
        for p in sorted(glob.glob(os.path.join(a.images, "*.elf"))):
            if os.path.basename(p).startswith("spu_"):
                images.append((os.path.splitext(os.path.basename(p))[0], p, "elf"))
                files.append(p)
        pm = os.path.join(a.images, "pm_wwsjob.raw")
        if os.path.exists(pm):
            images.append(("pm_wwsjob", pm, "raw@0xA00@0x2BF0"))
            files.append(pm)
    if not images:
        sys.exit("no inputs found")
    ok = True

    t1 = os.path.join(a.work, "t1")
    rc, out = sh([a.cc, "-O2", "-w", *fl, "-frounding-math", "-DSPU_WRCH_OUTLINE", "-I" + OLD_RT, "-o", t1,
                  os.path.join(HERE, "t1_old_vs_new.c"), *RT, "-lm"])
    if rc:
        sys.exit(out)
    rc, out = sh([t1, *files])
    last = next((ln for ln in out.splitlines() if ln.startswith("t1:")), out[-300:])
    print(("ok   " if " 0 words differ" in last else "FAIL ") + last)
    ok &= rc == 0 and " 0 words differ" in last

    with cf.ThreadPoolExecutor(a.jobs) as ex:
        futs = [ex.submit(t2_one, a.cc, fl, bc, a.work, n, p, k, a.rounds) for n, p, k in images]
        for f in futs:
            name, good, last = f.result()
            print(("ok   " if good else "FAIL ") + (last if last.startswith(name) else f"{name}: {last}"))
            ok &= good
    print("ALL PASSED" if ok else "FAILURES")
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
