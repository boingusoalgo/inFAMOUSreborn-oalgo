/* ppu2_sem_bc.c -- the instruction semantics as an LLVM bitcode module.
 *
 * Built by build.py with
 *     clang -O2 -emit-llvm -c -ffp-contract=off <target flags> [-DP2_LEAN] ppu2_sem_bc.c
 * and linked into each translated object (clang -mlink-builtin-bitcode), where every p2_* call
 * is inlined.
 */
#define P2 __attribute__((always_inline))
#include "ppu2_sem.h"
