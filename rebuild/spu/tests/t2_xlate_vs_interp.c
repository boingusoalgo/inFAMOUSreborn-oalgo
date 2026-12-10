/* t2_xlate_vs_interp.c -- translated code against the interpreter, on a real program.
 *
 * Built once per image: the image's translation (made with --budget) is linked in and named by
 * -DIMAGE=<name>_image. The image file is loaded into local store at its base. Each round starts
 * at one of the image's entry addresses with random registers and data, runs the translated code
 * with an instruction budget, then runs the interpreter from the same start for exactly the
 * number of instructions the translated code reported, and compares registers, local store,
 * program counter, exit reason and the channel traffic.
 *
 *   t2 <image file> <base> [rounds] [seed]
 */
#include "../rt/spu2.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern const spu2_image IMAGE;

static uint64_t rs;
static uint32_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return (uint32_t)(rs >> 16); }

/* a deterministic outside world: reads return a hash of what was asked so far, writes are hashed */
typedef struct { uint64_t h; uint64_t n; } world;
static void mix(world* w, uint32_t a, uint32_t b) { w->h = (w->h ^ a) * 0x100000001B3ull; w->h = (w->h ^ b) * 0x100000001B3ull; w->n++; }
static void e_rdch(spu2_state* s, uint32_t ch, spu2_v* out) { world* w = s->user; mix(w, 1, ch); *out = (spu2_v){ 0, 0, 0, (uint32_t)(w->h >> 20) & 0xFFFF }; }
static void e_wrch(spu2_state* s, uint32_t ch, const spu2_v* in) { world* w = s->user; mix(w, 2 + (ch << 8), (*in)[3]); }
static uint32_t e_rchcnt(spu2_state* s, uint32_t ch) { world* w = s->user; mix(w, 3, ch); return (uint32_t)(w->h >> 33) & 1; }
static uint32_t e_event(spu2_state* s) { world* w = s->user; mix(w, 4, 0); return (uint32_t)(w->h >> 35) & 1; }
static const spu2_env ENV = { e_rdch, e_wrch, e_rchcnt, NULL, e_event };

static uint8_t ls_a[SPU2_LS_SIZE], ls_b[SPU2_LS_SIZE], ls_0[SPU2_LS_SIZE], img[SPU2_LS_SIZE];
static spu2_state A, B;
static spu2_v G0[128];

int main(int argc, char** argv)
{
    if (argc < 3) { fprintf(stderr, "usage: t2 <image file | -> <base> [rounds] [seed]\n"
                                    "  -: no file, use the text the translation carries (ELF images)\n"); return 2; }
    uint32_t base; size_t n;
    if (!strcmp(argv[1], "-")) {
        base = IMAGE.code_lo; n = IMAGE.code_hi - IMAGE.code_lo; memcpy(img, IMAGE.bytes, n);
    } else {
        FILE* fp = fopen(argv[1], "rb"); if (!fp) { perror(argv[1]); return 2; }
        base = (uint32_t)strtoul(argv[2], 0, 0);
        n = fread(img, 1, sizeof img - base, fp); fclose(fp);
    }
    const int rounds = argc > 3 ? atoi(argv[3]) : 2000;
    rs = argc > 4 ? strtoull(argv[4], 0, 0) : 0x1234567ull; rs |= 1;
    spu2_image_register(&IMAGE);
    unsigned long bad = 0, n_budget = 0, n_other = 0, n_ret = 0, n_smc = 0; unsigned long long total = 0, interp = 0;
    for (int r = 0; r < rounds; r++) {
        /* local store: random data, the image on top, and a stack pointer that points into free space */
        for (uint32_t i = 0; i < SPU2_LS_SIZE; i += 4) { uint32_t v = (rnd() & 3) ? rnd() : (rnd() & 0xFF); memcpy(ls_0 + i, &v, 4); }
        memcpy(ls_0 + base, img, n);
        memcpy(ls_a, ls_0, SPU2_LS_SIZE); memcpy(ls_b, ls_0, SPU2_LS_SIZE);
        world wa = { 1469598103934665603ull, 0 }, wb = wa;
        spu2_state_init(&A, ls_a, &ENV, &wa);
        spu2_state_init(&B, ls_b, &ENV, &wb);
        for (int g = 0; g < 128; g++) {
            uint32_t k = rnd() % 8;
            spu2_v v = { rnd(), rnd(), rnd(), rnd() };
            if (k < 3) v[3] = 0x30000 + (rnd() & 0xFFF0);          /* pointers into free local store */
            else if (k < 5) v[3] = rnd() & 0xFF;
            A.gpr[g] = v;
        }
        A.gpr[1] = (spu2_v){ 0, 0, 0, 0x3F000 - (rnd() & 0xF0) };
        A.gpr[0] = (spu2_v){ 0, 0, 0, 0x3FF00 };                    /* return lands on zero words: stop */
        memset(ls_0 + 0x3FF00, 0, 16); memset(ls_a + 0x3FF00, 0, 16); memset(ls_b + 0x3FF00, 0, 16);
        memcpy(B.gpr, A.gpr, sizeof A.gpr); memcpy(G0, A.gpr, sizeof G0);
        const uint32_t start = IMAGE.entries[rnd() % IMAGE.n_entries].addr;
        const uint64_t budget = 1 + rnd() % 3000;
        A.pc = B.pc = start; A.budget = budget;
        spu2_reverify(&B);
        const uint32_t ea = spu2_run(&A);
        B.budget = A.icount;
        if (ea != SPU2_EXIT_BUDGET) B.budget = A.icount + 1;       /* the interpreter stops on its own, at the same place */
        const uint32_t eb = spu2_run_interp(&B);
        total += A.icount; interp += A.n_interp;
        if (ea == SPU2_EXIT_BUDGET) n_budget++; else n_other++;
        if (A.gpr[0][3] == 0x3FF00 && A.pc == 0x3FF04) n_ret++;
        /* a round whose random pointers made it overwrite its own code proves nothing: translated
         * code only notices at the next sync or dispatch, as documented */
        if (A.code_dirty || A.n_reverify > 1 || B.code_dirty) { n_smc++; continue; }
        const char* why = NULL;
        if (ea != eb) why = "exit reason";
        else if (A.pc != B.pc) why = "pc";
        else if (A.icount != B.icount) why = "instruction count";
        else if (memcmp(A.gpr, B.gpr, sizeof A.gpr)) why = "registers";
        else if (memcmp(ls_a, ls_b, SPU2_LS_SIZE)) why = "local store";
        else if (wa.h != wb.h || wa.n != wb.n) why = "channel traffic";
        else if (ea == SPU2_EXIT_STOP && A.stop_code != B.stop_code) why = "stop code";
        if (why && getenv("T2_DEBUG")) {
            static spu2_state A2, B2; static uint8_t la[SPU2_LS_SIZE], lb[SPU2_LS_SIZE];
            world xa = { 1469598103934665603ull, 0 }, xb = xa;
            memcpy(la, ls_0, SPU2_LS_SIZE); memcpy(lb, ls_0, SPU2_LS_SIZE);
            spu2_state_init(&A2, la, &ENV, &xa); spu2_state_init(&B2, lb, &ENV, &xb);
            memcpy(A2.gpr, G0, sizeof G0); memcpy(B2.gpr, G0, sizeof G0);
            A2.pc = B2.pc = start; A2.budget = budget; spu2_reverify(&B2);
            uint32_t xe = spu2_run(&A2); B2.budget = A2.icount + (xe != SPU2_EXIT_BUDGET); spu2_run_interp(&B2);
            fprintf(stderr, "rerun: A same %d, B same %d, A2==B2 %d, icount %llu/%llu csr %x\n", !memcmp(A.gpr, A2.gpr, sizeof A.gpr), !memcmp(B.gpr, B2.gpr, sizeof A.gpr), !memcmp(A2.gpr, B2.gpr, sizeof A.gpr), (unsigned long long)A.icount, (unsigned long long)A2.icount, _mm_getcsr());
        }
        if (why && !bad) {
            /* find the first block where the two part ways */
            const char* spu2_op_name_at(const uint8_t* ls, uint32_t pc);
            uint64_t last_ok = 0; uint32_t last_pc = start;
            const uint64_t K = A.icount;
            for (uint64_t k = 1; k <= K; k++) {
                memcpy(ls_a, ls_0, SPU2_LS_SIZE); memcpy(ls_b, ls_0, SPU2_LS_SIZE);
                world xa = { 1469598103934665603ull, 0 }, xb = xa;
                spu2_state_init(&A, ls_a, &ENV, &xa); spu2_state_init(&B, ls_b, &ENV, &xb);
                memcpy(A.gpr, G0, sizeof G0); memcpy(B.gpr, G0, sizeof G0);
                A.pc = B.pc = start; A.budget = k; spu2_reverify(&B);
                uint32_t xe = spu2_run(&A); B.budget = A.icount + (xe != SPU2_EXIT_BUDGET); spu2_run_interp(&B);
                if (A.icount == last_ok) continue;
                if (memcmp(A.gpr, B.gpr, sizeof A.gpr) || memcmp(ls_a, ls_b, SPU2_LS_SIZE) || A.pc != B.pc) {
                    fprintf(stderr, "first difference in the block at %05X (instructions %llu..%llu):\n", last_pc, (unsigned long long)last_ok, (unsigned long long)A.icount);
                    for (uint32_t q = last_pc; q < last_pc + 4 * (uint32_t)(A.icount - last_ok); q += 4)
                        fprintf(stderr, "   %05X %02X%02X%02X%02X %s\n", q, ls_0[q], ls_0[q+1], ls_0[q+2], ls_0[q+3], spu2_op_name_at(ls_0, q));
                    for (int g = 0; g < 128; g++) if (memcmp(&A.gpr[g], &B.gpr[g], 16))
                        fprintf(stderr, "   r%d %08X %08X %08X %08X | %08X %08X %08X %08X\n", g, A.gpr[g][3], A.gpr[g][2], A.gpr[g][1], A.gpr[g][0], B.gpr[g][3], B.gpr[g][2], B.gpr[g][1], B.gpr[g][0]);
                    break;
                }
                last_ok = A.icount; last_pc = A.pc;
            }
            bad++; continue;
        }
        if (why) {
            if (bad < 10) {
                fprintf(stderr, "%s: round %d start %05X budget %llu: %s differs (translated: exit %u pc %05X n %llu; interpreter: exit %u pc %05X n %llu)\n",
                        IMAGE.name, r, start, (unsigned long long)budget, why, ea, A.pc, (unsigned long long)A.icount, eb, B.pc, (unsigned long long)B.icount);
                if (!strcmp(why, "registers")) for (int g = 0; g < 128; g++) if (memcmp(&A.gpr[g], &B.gpr[g], 16))
                    { fprintf(stderr, "   r%d %08X %08X %08X %08X | %08X %08X %08X %08X\n", g, A.gpr[g][3], A.gpr[g][2], A.gpr[g][1], A.gpr[g][0], B.gpr[g][3], B.gpr[g][2], B.gpr[g][1], B.gpr[g][0]); break; }
            }
            bad++;
        }
    }
    printf("%-22s %d rounds, %llu instructions (%.1f%% in translated code), %lu ran out the budget, %lu ended earlier, %lu skipped (wrote over code), %lu differ\n",
           IMAGE.name, rounds, total, total ? 100.0 * (double)(total - interp) / (double)total : 0.0, n_budget, n_other, n_smc, bad);
    return bad ? 1 : 0;
}
