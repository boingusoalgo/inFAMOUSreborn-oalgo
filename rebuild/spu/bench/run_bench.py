#!/usr/bin/env python3
"""Build and run bench_old_vs_new for one job module.

usage: run_bench.py --old-dir <jobmod_xxx dir with spu_recomp_rc.c + spu_recomp.h>
                    --bin <module .bin> [--work /tmp/spubench] [--tries 40] [--reps 30]

The old generated C and the module binary come from an installed copy of the old port
(infamous-recomp/spu/). Neither is part of this repository.
"""
import argparse, os, re, shutil, subprocess, sys
HERE = os.path.dirname(os.path.abspath(__file__))
SPU = os.path.dirname(HERE)
REPO = os.path.dirname(os.path.dirname(SPU))
OLD_RT = os.path.join(REPO, "ps3recomp", "runtime", "spu")
FL = ["-mavx2", "-mfma", "-msse4.1", "-mbmi2"]

def run(cmd, **kw):
    subprocess.run(cmd, check=True, **kw)

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--old-dir", required=True); ap.add_argument("--bin", required=True)
    ap.add_argument("--work", default="/tmp/spubench"); ap.add_argument("--cc", default="clang")
    ap.add_argument("--tries", default="40"); ap.add_argument("--reps", default="30")
    ap.add_argument("--native", action="store_true", help="build both sides with -march=native instead of the AVX2 baseline")
    a = ap.parse_args()
    global FL
    if a.native:
        FL = ["-march=native"]
    name = os.path.basename(os.path.normpath(a.old_dir))
    w = os.path.join(a.work, name); os.makedirs(w, exist_ok=True)
    # the old file includes "../../runtime/spu/spu_helpers.h": give it that layout
    mod = os.path.join(w, "t", "spu", name); os.makedirs(mod, exist_ok=True)
    rt_link = os.path.join(w, "runtime")
    os.makedirs(rt_link, exist_ok=True)
    if not os.path.exists(os.path.join(rt_link, "spu")): os.symlink(OLD_RT, os.path.join(rt_link, "spu"))
    for f in ("spu_recomp_rc.c", "spu_recomp.h"): shutil.copy(os.path.join(a.old_dir, f), mod)
    # w/t/spu/<name>/../../runtime -> w/t/runtime
    if not os.path.exists(os.path.join(w, "t", "runtime")): os.symlink(rt_link, os.path.join(w, "t", "runtime"))
    hdr = open(os.path.join(mod, "spu_recomp.h")).read()
    addrs = sorted({int(x, 16) for x in re.findall(r"%s_spu_func_([0-9A-Fa-f]{8})\(" % re.escape(name), hdr)})
    with open(os.path.join(w, "old_table.inc"), "w") as o:
        for ad in addrs:
            o.write("void %s_rc_spu_func_%08X(spu_context*);\n" % (name, ad))
            # the plain (not register-cached) twins are only named in a table; give them bodies
            o.write("void %s_spu_func_%08X(spu_context* c) { (void)c; }\n" % (name, ad))
        o.write("static const struct { uint32_t addr; old_fn fn; } OLD_TABLE[] = {\n")
        for ad in addrs: o.write("  { 0x%X, %s_rc_spu_func_%08X },\n" % (ad, name, ad))
        o.write("};\n")
    inc = ["-I" + OLD_RT, "-I" + os.path.dirname(OLD_RT), "-I" + os.path.dirname(os.path.dirname(OLD_RT))]
    cc = a.cc
    run([cc, "-O2", "-w", *FL, *inc, "-c", os.path.join(mod, "spu_recomp_rc.c"), "-o", os.path.join(w, "old.o")])
    run([cc, "-O2", "-w", *FL, *inc, "-c", os.path.join(OLD_RT, "spu_drain.c"), "-o", os.path.join(w, "drain.o")])
    run([cc, "-O2", "-emit-llvm", "-c", "-frounding-math", "-ffp-contract=off", *FL,
         os.path.join(SPU, "rt", "spu2_sem_bc.c"), "-o", os.path.join(w, "sem.bc")])
    run([sys.executable, os.path.join(SPU, "spu_xlate.py"), "--raw", a.bin, "--base", "0x4000", "--jobmod",
         "--name", "bench", "-o", os.path.join(w, "new.ll")], stdout=subprocess.DEVNULL)
    run([cc, "-O2", "-c", "-x", "ir", os.path.join(w, "new.ll"), "-Xclang", "-mlink-builtin-bitcode", "-Xclang",
         os.path.join(w, "sem.bc"), "-Wno-override-module", *FL, "-o", os.path.join(w, "new.o")])
    exe = os.path.join(w, "bench")
    run([cc, "-O2", "-w", *FL, "-frounding-math", "-DIMAGE=bench_image", *inc, "-I" + w,
         os.path.join(HERE, "bench_old_vs_new.c"), os.path.join(SPU, "rt", "spu2_interp.c"),
         os.path.join(SPU, "rt", "spu2_rt.c"), os.path.join(SPU, "rt", "spu2_dp.c"),
         os.path.join(w, "old.o"), os.path.join(w, "drain.o"), os.path.join(w, "new.o"), "-lm", "-o", exe])
    run([exe, a.bin, "4000", a.tries, a.reps], stderr=subprocess.DEVNULL)

if __name__ == "__main__":
    main()
