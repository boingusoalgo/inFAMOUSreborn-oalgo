# PPU translator

Translates the game's PowerPC code to LLVM IR, one host function per guest function, with the guest
registers held in locals. It is built next to the old port: nothing in the old port is changed, the
result goes into the game only with a build option (off by default), and every translated function is tested against the old
port's generated C.

```
ppu_layout.py      runs the old lifter once and records what it decided: function boundaries,
                   jump tables, callee-save snapshots, import stubs, hand-patched functions
ppu_ops.py         instruction decoder
ppu_cfg.py         image, layout, branch classification, per-function control flow
ppu_xlate.py       translator: layout + image -> LLVM IR
build.py           translate + compile everything (checks the compiler version)
ppu_strip.py       removes translated functions from the lifted sources (wiring in)
wire.cmake         the game build's PORT_PPU2 option
wire_build.ps1     builds a wired copy of an installed game next to the normal one
rt/ppu2.h          the context (same layout as the old ppu_context) and the interface
rt/ppu2_sem.h      what every instruction does, written once, on register pointers
rt/ppu2_sem_bc.c   the same, compiled to bitcode and inlined into the translated code
tests/             old generated C vs new translation, function by function
bench/             old vs new on the port's list of hot functions
```

The game's code is not in this repository. Everything below takes paths to an installed copy
(`EBOOT.elf`, the generated `ppu_recomp_*.cpp` and `ppu_recomp.h`, `EBOOT.functions.json`,
`EBOOT.imports.json`).

## How it differs from the old PPU path

* **Registers in locals.** The old lifter writes one line of C per instruction and every register
  access is a load or store in `ppu_context`; a later pass (`ppu_regcache.py`) caches the integer
  registers in the hottest functions. Here every register of every function (integer, float,
  vector, the eight CR fields, XER, LR, CTR) is a local that LLVM turns into SSA values. A function
  loads at entry only what it reads before writing, and writes back only what it changed and
  something outside can see: before a call, before an exit. After a call it reloads only what it
  goes on to read.
* **Same interface as the old code.** A translated function is `void p2f_XXXXXXXX(ppu_context*)`,
  the same shape as the old `func_XXXXXXXX`, with the context complete at every call and return.
  So old and new functions can be mixed freely, one function at a time, and the old dispatcher,
  trampoline, HLE stubs and memory accessors are used as they are.
* **Guest tail calls are host tail calls** (`musttail`) between translated functions. A call into
  an old function is followed by the old trampoline drain, so a translated function never returns
  with a tail call still pending.
* **Vectors without byte swapping.** A vector register is held with its bytes reversed, so guest
  element slots are host lanes; a vector load or store is one byte shuffle and arithmetic needs
  none. The old code swaps per access and per instruction. This is where most of the measured gain
  comes from.
* **Through LLVM.** Each instruction is a call to its semantic function, inlined from bitcode.

## What is kept identical to the old port, on purpose

The old port is the reference, so its behaviour is copied even where it is not what a real PS3
does. The translator reproduces among others: no summary-overflow bit from compares, CTR
truncated to 32 bits by `mtctr`/`bdnz`, `ld r2,N(r1)` after a call restoring the fixed TOC, the
callee-save snapshots the old lifter inserts (taken from the lifter's own decisions, not
re-derived), the fixed-point conversions ignoring their scale, and the old float rules below.

### Float and vector accuracy, NaN checks

* `-ffp-contract=off` everywhere; `fmadd` and friends use a true fused multiply-add, `vmaddfp`
  and `vnmsubfp` use separate multiply and add, as the old port does.
* Scalar float results follow the old port's NaN rule (first NaN operand, made quiet; otherwise the
  default NaN). The old code tests the operands before every operation. Here the operation runs
  first and only a NaN result takes the out-of-line path that picks the right NaN, so the normal
  path has one compare that is never taken.
* Vector float operations use the same host instructions as the old port, in the same operand
  order where the order is visible in the result (`vmaxfp`, `vminfp`, compares).

### Known differences from the old code

Found by the tests; both only concern which NaN bit pattern comes out.

1. A vector float operation with **two NaN operands of different payload**: which payload survives
   depends on the operand order the compiler picks for the host instruction, in the old code as
   much as here. Seen in `vmaddfp`. The tests have a mode that treats all vector NaN results as
   equal (`--canon-nan`) to look past this.
2. A float that is only loaded and stored (`lfs` then `stfs`) keeps a **signalling NaN** bit pattern
   here, where the old code sets the quiet bit on the way through double. A real PS3 keeps the bit
   pattern too. 6 of 27,092 functions showed it under random inputs.

## Not translated

213 of 27,305 functions stay on the old code and are called through `func_XXXXXXXX`:

* 194 import stubs (they are replaced by HLE calls anyway),
* 18 functions whose installed C was patched by hand (found by comparing the lifter's output with
  the installed files; `ppu_layout.py --installed`),
* 1 function that uses `vcfsx` with a non-zero scale, which the old port gets wrong.

Conditional calls and instructions the decoder does not know make a function fall back to the old
code with the reason recorded in `<name>.json`. The game has none beyond the list above.

## Building

```
python3 ppu_layout.py EBOOT.elf --functions EBOOT.functions.json --hle-stubs EBOOT.imports.json \
        --installed DIR_WITH_ppu_recomp_cpp -o layout.json
python3 build.py EBOOT.elf --layout layout.json --out OUT [--lean]
```

`build.py` writes 16 IR files and objects plus `ppu_table.o`, an array `ppu_functions` of
`{address, function}` for every guest function (the new function where there is one, the old one
otherwise). Translating takes about 15 s; compiling all of it takes about 5 minutes on 4 cores.

**Compiler.** Results are for clang 18.1.3. Float results depend on the compiler not merging or
reordering operations, so `build.py` refuses any other major version unless `--any-compiler` is
given; run the tests again before trusting another version.

## Wiring in

`-DPORT_PPU2=HOT` or `ALL` on the game's CMake build (`infamous-recomp/CMakeLists.txt`) swaps the new
functions in; `OFF` (the default) changes nothing. `wire.cmake` does the work:

1. `ppu_layout.py` runs the old lifter on `EBOOT.elf` to get the old boundaries.
2. `build.py --as-old` translates and compiles the chosen functions (`HOT`: the port's hot list,
   `ALL`: everything translatable). Each new function is **defined under the old function's own
   symbol** (the C++ name of `func_XXXXXXXX`, spelt for the target with `--abi msvc|itanium`), so
   old callers, the function table and the runtime reach it directly, with no thunk.
3. `ppu_strip.py` removes those functions from copies of the lifted sources; the register-cache
   and lean-accessor passes and the compiler then see only what is left.

The lean memory accessors are used exactly where the old port uses them: for the functions in its
list, and only with `PORT_PPU_MEMLEAN=ALL`. Everything else gets the checked accessors.

On an installed copy, `wire_build.ps1 [-Mode ALL|HOT|OFF]` builds into
`infamous-recomp\build-ppu2-<mode>` with the settings of the normal build and writes a launcher
`Play inFamous (new PPU <mode>).cmd`. The normal build is not touched. To measure:

```
powershell -ExecutionPolicy Bypass -File harness\bench\run_bench.ps1 -Scene city -Label ppu2 ^
    -Exe infamous-recomp\build-ppu2-all\inFamousRecomp.exe
```

Things to know:

* The new functions are compiled from LLVM IR, so the port's PGO profile does not apply to them;
  the old functions they replace had it.
* The wired build uses whatever clang the game build uses (`--any-compiler`). The function tests
  were run with clang 18.1.3 and 19.1.1.
* A jump from a new function to an old one is a call followed by the old trampoline drain, so a
  long chain of tail jumps that alternates between old and new code uses host stack. With `ALL`
  only 213 functions are old.

## Tests

```
python3 tests/run_tests.py --elf EBOOT.elf --layout layout.json --installed DIR --all --canon-nan
```

For every translated function the old C and the new translation are compiled into one program and
run from the same random register and memory states (16 per function, biased towards pointers,
small numbers and special float values). Every guest call is intercepted, its register state
hashed and the registers scrambled the same way for both sides; every store is logged. The two
sides must produce the same sequence of calls and stores and the same final context. On a
difference the runner re-runs with a per-instruction trace and names the first instruction where
the registers part.

Result on the EU disc (BCES00220), clang 18.1.3:

```
functions 27092 of 27092   compared 26832   cut short only 260
mismatching 6   unexplained 0
```

"Cut short" are functions that did not finish from any random state (loops, or more than 20,000
events); they are compared up to the cut. The 6 are difference 2 above. Without `--canon-nan`
about one function in 400 additionally shows difference 1.

What the tests do not cover: real game states (inputs are random), anything that depends on what
a callee does, and timing. Injected errors in the semantics were caught by the same run.

## Benchmark

```
python3 bench/run_bench.py --elf EBOOT.elf --layout layout.json --installed DIR
```

Old side: the installed C for the port's hot-function list (`v243A_mem_hot.txt`, 284 functions),
passed through the same `ppu_regcache.py` and `ppu_memacc_v243.py` passes the port's build uses,
compiled with the port's flags. New side: the translation with the same lean memory accessors.
Each function is called from made-up states with every callee replaced by an empty function.

clang 18.1.3, 4-core cloud VM, 4 states per function, 276 functions timed:

| | old time / new time |
|---|---|
| geometric mean | 1.36 |
| median | 1.15 |
| functions with vector instructions (133) | 1.72 |
| functions without (143) | 1.09 |
| 10th / 90th percentile | 0.93 / 2.67 |
| summed time | 1.15 |

31 functions are more than 5% slower than the old code (worst 0.48), 197 more than 5% faster.

Read this with care:

* The states are made up and the callees are empty. It measures the function bodies only.
* Neither side uses the profile (PGO) the real build uses; the profile was written by another
  compiler version and cannot be applied here.
* The old side already has its integer registers cached in these functions, which is why the gain
  outside vector code is small. Functions outside the hot list were not timed.
* Why some functions are slower was not investigated one by one. The likely cause (a guess) is
  calls: the new code writes back and reloads every register a callee might touch.

## Next

* Per-callee summaries of which registers a function reads and writes, so that a call only
  writes back and reloads those.
* Measure the wired build in the three benchmark scenes.
* The Windows build (clang-cl) of the IR is untested; the cloud machine has no Windows SDK.
