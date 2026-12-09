/* spu2_sem_bc.c -- the instruction semantics as an LLVM bitcode module.
 *
 * Built with:  clang -O2 -emit-llvm -c -frounding-math -ffp-contract=off <target flags> spu2_sem_bc.c
 * and linked into each translated program (clang -mlink-builtin-bitcode), where every
 * spu2_op_* call is inlined.
 */
#define SPU2_SEM __attribute__((always_inline))
#include "spu2_sem.h"
