/* t1_old_vs_new.c -- every instruction word of real SPU programs, executed once by the old port's
 * interpreter (the reference) and once by the new semantics, from the same random state.
 *
 *   t1_old_vs_new <file>...      raw code files (job modules, SPU ELFs); every distinct word is tested
 *
 * Instructions with effects outside registers and local store (channels, stop, interrupts) and the
 * two the old interpreter treats as no-ops (mfspr, fscrrd) are skipped.
 */
#include "../../../ps3recomp/runtime/spu/spu_interp.c"
#include "../rt/spu2.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

u128 spu_rdch(spu_context* c, uint32_t ch) { (void)c;(void)ch; u128 z; memset(&z,0,sizeof z); return z; }
void spu_wrch(spu_context* c, uint32_t ch, u128 v) { (void)c;(void)ch;(void)v; }
uint32_t spu_rchcnt(spu_context* c, uint32_t ch) { (void)c;(void)ch; return 1; }
int g_spu_ls_watch_n, g_spu_ls_probe, g_wws_read_probe, g_wws_code_probe, g_spu_smc_watch;
spu_lifted_fn spu_lifted_lookup(const spu_context* c, uint32_t a) { (void)c;(void)a; return 0; }
void spu_spurs_taskset_syscall(spu_context* c) { (void)c; }
SPU_THREAD_LOCAL spu_laneprof_tls g_spu_lp;
volatile int g_ab_mask, g_abx; volatile uint32_t g_spu_fn_reg_gen; uint8_t g_spu_fn_bitmap[0x40000 / 32];
spu_plug_fn_t spu_plug_lookup(spu_context* c, uint32_t pc) { (void)c;(void)pc; return 0; }
void spu_wws_jobapi_trace(spu_context* c) { (void)c; }
void spu_ls_watch_slow(uint32_t l, int w, const uint8_t* p, uint32_t pc, uint32_t lr) { (void)l;(void)w;(void)p;(void)pc;(void)lr; }

const char* spu2_op_name_at(const uint8_t* ls, uint32_t pc);

static uint64_t rs = 0x9E3779B97F4A7C15ull;
static uint32_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return (uint32_t)(rs >> 16); }
static uint32_t rword(void)
{
    static const uint32_t sp[] = { 0, 1, 0xFFFFFFFFu, 0x80000000u, 0x7FFFFFFFu, 0x3F800000u, 0xBF800000u, 0x7F800000u,
        0xFF800000u, 0x7FC00000u, 0x00800000u, 0x007FFFFFu, 0x00000001u, 0x7F7FFFFFu, 0xFF7FFFFFu, 0x40490FDBu,
        0x4F000000u, 0xCF000000u, 0x4F800000u, 0x5F000000u, 0x00010000u, 0x0000FFFFu, 0x00008000u, 0x80008000u };
    uint32_t k = rnd() % 10;
    if (k < 3) return sp[rnd() % (sizeof sp / sizeof sp[0])];
    if (k < 5) return rnd() & 0x7F;                       /* shift counts, small indexes */
    if (k < 6) return (rnd() & 0x3FFF0u);                 /* local-store addresses */
    if (k < 7) { float f = (float)((int32_t)rnd() >> (rnd() & 31)) / (float)(1 + (rnd() & 0xFFFF)); uint32_t u; memcpy(&u, &f, 4); return u; }
    return rnd();
}

static spu_context octx;
static spu2_state nst;
static uint8_t nls[SPU2_LS_SIZE];
static uint8_t* seen;

int main(int argc, char** argv)
{
    unsigned long tested = 0, words = 0, skipped = 0, bad = 0;
    int reps = 6;
    seen = calloc(1u << 29, 1);
    spu_context_init(&octx, 0);
    for (uint32_t i = 0; i < SPU2_LS_SIZE; i += 4) { uint32_t r = rnd(); memcpy(octx.ls + i, &r, 4); }
    memcpy(nls, octx.ls, SPU2_LS_SIZE);
    octx.image_id = -1;
    unsigned csr = spu2_fpmode_enter();
    for (int f = 1; f < argc; f++) {
        FILE* fp = fopen(argv[f], "rb"); if (!fp) { perror(argv[f]); return 2; }
        static uint8_t buf[1 << 20]; size_t n = fread(buf, 1, sizeof buf, fp); fclose(fp);
        for (size_t off = 0; off + 4 <= n; off += 4) {
            uint32_t w = ((uint32_t)buf[off] << 24) | (buf[off + 1] << 16) | (buf[off + 2] << 8) | buf[off + 3];
            if (seen[w >> 3] & (1 << (w & 7))) continue;
            seen[w >> 3] |= (uint8_t)(1 << (w & 7));
            const uint32_t pc = 0x20000 + ((rnd() & 0x3FF) << 2);
            uint8_t save[4]; memcpy(save, nls + pc, 4);
            uint8_t be[4] = { (uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w };
            memcpy(nls + pc, be, 4); memcpy(octx.ls + pc, be, 4);
            const char* nm = spu2_op_name_at(nls, pc);
            int skip = !strcmp(nm, "unknown") || !strcmp(nm, "rdch") || !strcmp(nm, "wrch") || !strcmp(nm, "rchcnt") ||
                       !strcmp(nm, "stop") || !strcmp(nm, "stopd") || !strcmp(nm, "mfspr") || !strcmp(nm, "fscrrd") ||
                       !strcmp(nm, "bisled") || !strcmp(nm, "iret") || !strcmp(nm, "dftsv");
            words++;
            if (skip) { skipped++; memcpy(nls + pc, save, 4); memcpy(octx.ls + pc, save, 4); continue; }
            for (int r = 0; r < reps; r++) {
                for (int g = 0; g < 128; g++) {
                    uint32_t v[4] = { rword(), rword(), rword(), rword() };
                    if ((rnd() & 7) == 0) v[1] = v[2] = v[3] = v[0];
                    memcpy(&octx.gpr[g], v, 16);
                    nst.gpr[g] = spu2_from_old(v);
                }
                octx.pc = pc; octx.status = SPU_STATUS_RUNNING; octx.stop_code = 0;
                nst.ls = nls; nst.pc = pc; nst.exit = 0; nst.budget = ~0ull; nst.hull_lo = 0; nst.hull_hi = 0;
                int ostop = spu_step(&octx);
                uint32_t nexit = spu2_interp_step(&nst);
                tested++;
                int diff = 0;
                if (ostop && nexit) { /* both halted (conditional halt) */ }
                else if (ostop || nexit) diff = 1;
                else if (octx.pc != nst.pc) diff = 2;
                if (!diff) for (int g = 0; g < 128; g++) {
                    uint32_t v[4]; spu2_to_old(nst.gpr[g], v);
                    if (memcmp(v, &octx.gpr[g], 16)) { diff = 3 + g; break; }
                }
                if (!diff && memcmp(nls, octx.ls, SPU2_LS_SIZE)) diff = 200;
                if (diff) {
                    if (bad < 40) {
                        fprintf(stderr, "DIFF %s word %08X: kind %d (old stop %d pc %05X, new exit %u pc %05X)\n", nm, w, diff, ostop, octx.pc, nexit, nst.pc);
                        if (diff >= 3 && diff < 200) { int g = diff - 3; uint32_t v[4]; spu2_to_old(nst.gpr[g], v);
                            fprintf(stderr, "   r%d old %08X %08X %08X %08X  new %08X %08X %08X %08X\n", g,
                                    octx.gpr[g]._u32[0], octx.gpr[g]._u32[1], octx.gpr[g]._u32[2], octx.gpr[g]._u32[3], v[0], v[1], v[2], v[3]); }
                    }
                    bad++;
                    memcpy(nls, octx.ls, SPU2_LS_SIZE);
                    break;
                }
            }
            memcpy(nls + pc, save, 4); memcpy(octx.ls + pc, save, 4);
        }
    }
    spu2_fpmode_leave(csr);
    printf("t1: %lu distinct words, %lu skipped, %lu executions, %lu words differ\n", words, skipped, tested, bad);
    return bad ? 1 : 0;
}
