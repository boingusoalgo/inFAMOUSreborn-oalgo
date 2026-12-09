/* Speed of the new translation against the old port's generated C, on the same guest work.
 *
 * Links one job module twice: the old port's spu_recomp_rc.c (with the old drain loop,
 * ps3recomp/runtime/spu/spu_drain.c, and small stand-ins for the rest of the old runtime) and
 * the new translation of the same module. The interpreter first finds calls that return on their
 * own: a function entry, made-up arguments, no channel use, back at the link address. Each of
 * those is then timed in both, and the final registers and local store are compared.
 *
 * The arguments are made up, so this measures code quality on short calls, not a real job mix.
 *
 * Build and run with bench/run_bench.py.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <x86intrin.h>

#define SPU_WRCH_OUTLINE
#include "spu_context.h"
#include "spu_helpers.h"
#include "../rt/spu2.h"

extern const spu2_image IMAGE;

/* ---- stand-ins for the old runtime ---- */
typedef void (*old_fn)(spu_context*);
static old_fn s_old_fn[SPU_LS_SIZE / 4];
static int s_old_fail;
volatile int g_ab_mask = 0, g_yz_lockstep_on = 0;
int g_spu_xfloat = 1;
void yz_lockstep_tick(spu_context* c) { (void)c; }
void spu_check_stack_reset(spu_context* c, void (*f)(spu_context*)) { (void)c; (void)f; }
void spu_restart_dispatch(spu_context* c) { s_old_fail = 1; c->status = SPU_STATUS_STOPPED_BY_STOP; }
void spu_wws_job_refresh_ovl(spu_context* c, uint32_t pc) { (void)c; (void)pc; }
old_fn spu_ib_lean_resolve(spu_context* c) { (void)c; return 0; }
void spu_register_function(uint32_t a, old_fn f) { (void)a; (void)f; }
void spu_rc_add_pairs(const void* const* p, unsigned n) { (void)p; (void)n; }
old_fn spu_lookup(uint32_t addr, int image) { (void)image; return s_old_fn[(addr & SPU_LS_MASK) >> 2]; }
void spu_stop(spu_context* c) { s_old_fail = 1; c->status = SPU_STATUS_STOPPED_BY_STOP; }
void spu_halt(spu_context* c) { s_old_fail = 1; c->status = SPU_STATUS_STOPPED_BY_STOP; }
u128 spu_rdch(spu_context* c, uint32_t ch) { (void)ch; s_old_fail = 1; c->status = SPU_STATUS_STOPPED_BY_STOP; u128 z; memset(&z, 0, 16); return z; }
void spu_wrch(spu_context* c, uint32_t ch, u128 v) { (void)ch; (void)v; s_old_fail = 1; c->status = SPU_STATUS_STOPPED_BY_STOP; }
#define SENTINEL 0x3FF00u
static int s_old_done;
void spu_indirect_branch(spu_context* c)
{
    c->pc &= SPU_LS_MASK;
    if (c->pc == SENTINEL) { s_old_done = 1; return; }
    old_fn f = s_old_fn[c->pc >> 2];
    if (!f) { s_old_fail = 1; return; }
    __attribute__((musttail)) return f(c);
}
#include "old_table.inc"     /* generated: OLD_TABLE[] = { {addr, rc function}, ... } */

/* ---- the new side ---- */
typedef struct { int chan; } W;
static void e_rdch(spu2_state* s, uint32_t ch, spu2_v* o) { (void)ch; ((W*)s->user)->chan = 1; memset(o, 0, 16); s->exit = SPU2_EXIT_ENV; }
static void e_wrch(spu2_state* s, uint32_t ch, const spu2_v* i) { (void)ch; (void)i; ((W*)s->user)->chan = 1; s->exit = SPU2_EXIT_ENV; }
static uint32_t e_cnt(spu2_state* s, uint32_t ch) { (void)ch; ((W*)s->user)->chan = 1; return 1; }
static const spu2_env ENV = { e_rdch, e_wrch, e_cnt, NULL, NULL };

static uint64_t rs = 0x9E3779B97F4A7C15ull;
static uint32_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return (uint32_t)(rs >> 16); }

typedef struct { uint32_t entry; uint64_t icount; uint32_t reg[128][4]; uint32_t npages; uint16_t pages[64];
                 uint64_t t_old, t_new; } Case;

#define DATA_LO 0x20000u
#define DATA_HI 0x38000u
static void make_regs(uint32_t reg[128][4])
{
    for (int g = 0; g < 128; g++) {
        uint32_t k = rnd() % 8, v;
        if (k < 3) v = DATA_LO + (rnd() % (DATA_HI - DATA_LO - 0x2000) & ~0xFu);   /* a pointer into scratch data */
        else if (k < 6) v = rnd() % 64;                                           /* a small count */
        else v = rnd();
        reg[g][0] = v;
        for (int i = 1; i < 4; i++) reg[g][i] = (k == 7) ? rnd() : (k < 3 ? v : rnd() % 64);
    }
    reg[0][0] = SENTINEL; reg[0][1] = reg[0][2] = reg[0][3] = 0;
    reg[1][0] = 0x3E000; reg[1][1] = 0x1000; reg[1][2] = reg[1][3] = 0;
}

static uint8_t *ls0, *ls_new, *ls_old;
static void restore_pages(uint8_t* ls, const Case* c)
{ for (uint32_t i = 0; i < c->npages; i++) memcpy(ls + c->pages[i] * 4096u, ls0 + c->pages[i] * 4096u, 4096); }
static void load_new(spu2_state* s, const Case* c)
{
    for (int g = 0; g < 128; g++) s->gpr[g] = spu2_from_old(c->reg[g]);
    s->pc = c->entry; s->exit = 0; s->depth = 0; s->code_dirty = 0; s->icount = 0;
}
static int run_new(spu2_state* s)
{
    for (int hops = 0; hops < 100000; hops++) {
        if (s->exit) return 0;
        if (s->pc == SENTINEL) return 1;
        spu2_fn f = spu2_lookup(s, s->pc);
        if (!f) return 0;
        f(s);
    }
    return 0;
}
static int run_old(spu_context* c, const Case* k)
{
    extern SPU_THREAD_LOCAL void (*g_spu_trampoline_fn)(spu_context*);
    c->pc = k->entry; c->status = SPU_STATUS_RUNNING; c->host_depth = 0;
    s_old_done = 0; s_old_fail = 0;
    g_spu_trampoline_fn = s_old_fn[k->entry >> 2];
    while (g_spu_trampoline_fn && !s_old_done && !s_old_fail) {
        old_fn f = g_spu_trampoline_fn; g_spu_trampoline_fn = 0;
        f(c);
    }
    g_spu_trampoline_fn = 0;
    return s_old_done && !s_old_fail;
}

int main(int argc, char** argv)
{
    if (argc < 3) { fprintf(stderr, "usage: bench <module.bin> <base hex> [tries per entry] [reps]\n"); return 2; }
    uint32_t base = (uint32_t)strtoul(argv[2], 0, 16);
    int tries = argc > 3 ? atoi(argv[3]) : 40, reps = argc > 4 ? atoi(argv[4]) : 30;
    ls0 = aligned_alloc(4096, SPU2_LS_SIZE); ls_new = aligned_alloc(4096, SPU2_LS_SIZE); ls_old = aligned_alloc(4096, SPU2_LS_SIZE);
    memset(ls0, 0, SPU2_LS_SIZE);
    FILE* f = fopen(argv[1], "rb"); if (!f) { perror(argv[1]); return 2; }
    size_t n = fread(ls0 + base, 1, SPU2_LS_SIZE - base, f); fclose(f); (void)n;
    for (uint32_t a = DATA_LO; a < DATA_HI; a += 4) {            /* scratch data: small ints and floats */
        uint32_t k = rnd() % 4, v = k == 0 ? rnd() % 256 : k == 1 ? 0 : 0;
        if (k >= 2) { float x = (float)(int)(rnd() % 2000 - 1000) / 16.0f; memcpy(&v, &x, 4); }
        ls0[a] = v >> 24; ls0[a + 1] = v >> 16; ls0[a + 2] = v >> 8; ls0[a + 3] = v;
    }
    ls0[SENTINEL + 3] = 0;  /* stop 0 at the link address */
    for (unsigned i = 0; i < sizeof OLD_TABLE / sizeof OLD_TABLE[0]; i++) s_old_fn[OLD_TABLE[i].addr >> 2] = OLD_TABLE[i].fn;

    spu2_image_register(&IMAGE);
    W w = {0};
    static spu2_state S; static spu_context C;
    unsigned csr = spu2_fpmode_enter();

    /* 1. find calls that return on their own */
    Case* cases = 0; size_t nc = 0, cap = 0;
    uint8_t* lsi = aligned_alloc(4096, SPU2_LS_SIZE);
    for (uint32_t e = 0; e < IMAGE.n_entries; e++) {
        uint32_t pc = IMAGE.entries[e].addr;
        if (!s_old_fn[pc >> 2]) continue;
        for (int t = 0; t < tries; t++) {
            Case c; memset(&c, 0, sizeof c); c.entry = pc; make_regs(c.reg);
            memcpy(lsi, ls0, SPU2_LS_SIZE);
            spu2_state_init(&S, lsi, &ENV, &w); spu2_reverify(&S); w.chan = 0;
            load_new(&S, &c); S.budget = 200000;
            uint32_t ex = spu2_run_interp(&S);
            if (ex != SPU2_EXIT_STOP || S.pc != SENTINEL + 4 || w.chan || S.code_dirty || S.icount < 24) continue;
            if (memcmp(lsi + IMAGE.code_lo, ls0 + IMAGE.code_lo, IMAGE.code_hi - IMAGE.code_lo)) continue;
            c.icount = S.icount - 1;
            int ok = 1;
            for (uint32_t p = 0; p < SPU2_LS_SIZE / 4096; p++)
                if (memcmp(lsi + p * 4096, ls0 + p * 4096, 4096)) { if (c.npages == 64) { ok = 0; break; } c.pages[c.npages++] = (uint16_t)p; }
            if (!ok) continue;
            if (nc == cap) { cap = cap ? cap * 2 : 256; cases = realloc(cases, cap * sizeof *cases); }
            c.t_old = c.t_new = ~0ull;
            cases[nc++] = c;
        }
    }

    /* 2. time them */
    memcpy(ls_new, ls0, SPU2_LS_SIZE); memcpy(ls_old, ls0, SPU2_LS_SIZE);
    spu2_state_init(&S, ls_new, &ENV, &w); spu2_reverify(&S);
    memset(&C, 0, sizeof C); C.ls = ls_old; C.image_id = 1;
    { extern int g_spu_ibf; g_spu_ibf = 1; }
    size_t used = 0, mismatch = 0, dropped = 0;
    struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0); uint64_t c0 = __rdtsc();
    for (int r = 0; r < reps + 1; r++) {
        for (size_t i = 0; i < nc; i++) {
            Case* c = &cases[i];
            if (!c->icount) continue;
            load_new(&S, c);
            uint64_t a = __rdtsc(); int okn = run_new(&S); uint64_t b = __rdtsc();
            for (int g = 0; g < 128; g++) memcpy(&C.gpr[g], c->reg[g], 16);
            uint64_t d = __rdtsc(); int oko = run_old(&C, c); uint64_t e2 = __rdtsc();
            if (!okn || !oko) { c->icount = 0; dropped++; memcpy(ls_new, ls0, SPU2_LS_SIZE); memcpy(ls_old, ls0, SPU2_LS_SIZE); spu2_reverify(&S); continue; }
            if (r == 0) {       /* warm-up pass: also check both did the same thing */
                int diff = memcmp(ls_new, ls_old, SPU2_LS_SIZE) != 0;
                for (int g = 0; g < 128 && !diff; g++) { uint32_t v[4]; spu2_to_old(S.gpr[g], v); diff = memcmp(v, &C.gpr[g], 16) != 0; }
                if (diff && getenv("BENCH_DETAIL") && mismatch < 12) {
                    fprintf(stdout, "  differs: entry %05X insns %llu", c->entry, (unsigned long long)c->icount);
                    for (int g = 0, k = 0; g < 128 && k < 3; g++) { uint32_t v[4]; spu2_to_old(S.gpr[g], v);
                        if (memcmp(v, &C.gpr[g], 16)) { k++; fprintf(stdout, "  r%d old %08X %08X %08X %08X new %08X %08X %08X %08X", g,
                            C.gpr[g]._u32[0], C.gpr[g]._u32[1], C.gpr[g]._u32[2], C.gpr[g]._u32[3], v[0], v[1], v[2], v[3]); } }
                    if (memcmp(ls_new, ls_old, SPU2_LS_SIZE)) fprintf(stdout, "  local store differs");
                    fprintf(stdout, "\n");
                }
                if (diff) { mismatch++; c->icount = 0; memcpy(ls_new, ls0, SPU2_LS_SIZE); memcpy(ls_old, ls0, SPU2_LS_SIZE); continue; }
            } else {
                if (b - a < c->t_new) c->t_new = b - a;
                if (e2 - d < c->t_old) c->t_old = e2 - d;
            }
            restore_pages(ls_new, c); restore_pages(ls_old, c);
        }
    }
    uint64_t c1 = __rdtsc(); clock_gettime(CLOCK_MONOTONIC, &t1);
    double ns_per_tick = ((t1.tv_sec - t0.tv_sec) * 1e9 + (t1.tv_nsec - t0.tv_nsec)) / (double)(c1 - c0);
    uint64_t ti = 0, to = 0, tn = 0; double lr = 0;
    for (size_t i = 0; i < nc; i++) if (cases[i].icount) {
        used++; ti += cases[i].icount; to += cases[i].t_old; tn += cases[i].t_new;
        lr += __builtin_log((double)cases[i].t_old / (double)cases[i].t_new);
    }
    spu2_fpmode_leave(csr);
    if (getenv("BENCH_DETAIL")) {   /* per entry: instructions, old and new ns/insn */
        for (size_t i = 0; i < nc; ) {
            size_t j = i; uint64_t a = 0, b = 0, k = 0; unsigned m = 0;
            for (; j < nc && cases[j].entry == cases[i].entry; j++) if (cases[j].icount) { m++; k += cases[j].icount; a += cases[j].t_old; b += cases[j].t_new; }
            if (m) printf("  %05X  calls %3u  insns %8llu  old %6.3f  new %6.3f  old/new %.2f\n", cases[i].entry, m, (unsigned long long)k,
                          a * ns_per_tick / k, b * ns_per_tick / k, (double)a / b);
            i = j;
        }
    }
    printf("%s: %zu calls found, %zu timed (%zu dropped, %zu gave different results), %llu guest instructions\n",
           IMAGE.name, nc, used, dropped, mismatch, (unsigned long long)ti);
    if (used) printf("  old %.3f ns/insn   new %.3f ns/insn   total time ratio old/new %.2fx   per-call geometric mean %.2fx\n",
           to * ns_per_tick / ti, tn * ns_per_tick / ti, (double)to / tn, __builtin_exp(lr / used));
    return 0;
}
