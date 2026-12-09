/* spu2_dp.c -- SPU double-precision arithmetic.
 *
 * SPU doubles round to nearest and keep denormals, while single precision (everything else)
 * runs with the host in round-toward-zero, flush-to-zero, denormals-are-zero. So these few
 * operations switch MXCSR for their duration. That is only safe where the compiler keeps float
 * operations in order relative to the switch, which is what FENV_ACCESS guarantees; inlined
 * into translated code it would not hold. The multiply-add forms round once (fused).
 */
#include "spu2.h"
#include <math.h>
#include <xmmintrin.h>

#pragma STDC FENV_ACCESS ON

__attribute__((noinline))
void spu2_rt_dp(uint32_t op, spu2_v* t, const spu2_v* a, const spu2_v* b)
{
    double x[2], y[2], z[2];
    const unsigned csr = _mm_getcsr();
    memcpy(x, a, 16); memcpy(y, b, 16); memcpy(z, t, 16);
    _mm_setcsr(csr & ~0xE040u);
    for (int i = 0; i < 2; i++) {
        switch (op) {
        case 0: z[i] = x[i] + y[i]; break;
        case 1: z[i] = x[i] - y[i]; break;
        case 2: z[i] = x[i] * y[i]; break;
        case 3: z[i] = fma(x[i], y[i], z[i]); break;
        case 4: z[i] = fma(x[i], y[i], -z[i]); break;
        case 5: z[i] = fma(-x[i], y[i], z[i]); break;
        default: z[i] = -fma(x[i], y[i], z[i]); break;
        }
    }
    _mm_setcsr(csr);
    memcpy(t, z, 16);
}
