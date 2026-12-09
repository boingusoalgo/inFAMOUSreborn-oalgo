/* spu2_interp.c -- fallback interpreter.
 *
 * Runs whatever the translator did not turn into host code: code that only exists at run time
 * (generated or patched in local store), and indirect-branch targets the translator did not find.
 * It reads the instruction from local store on every step, so it is always right about what the
 * code currently is, and it calls the same spu2_op_* functions the translated code inlines.
 */
#include "spu2.h"
#include <stdio.h>

enum {
#define SPU2_OP(name, fmt, opc, kind, rt) OP_##name,
#include "spu2_optable.inc"
#undef SPU2_OP
    OP_COUNT, OP_unknown = OP_COUNT
};
enum { F_RRR, F_RI18, F_RI16, F_RI10, F_RI8, F_RR, F_RI7 };
enum { K_SPECIAL, K_TAB, K_TA, K_TABC, K_TAI, K_TI };

typedef struct { uint16_t op; uint8_t rt, ra, rb, rc; int32_t imm; uint32_t target; } spu2_dec;

/* data-op wrappers, one per instruction, grouped by signature */
#define SPU2_W_SPECIAL(name)
#define SPU2_W_TAB(name)  static void w_##name(spu2_state* s, const spu2_dec* d) { spu2_op_##name(&s->gpr[d->rt], &s->gpr[d->ra], &s->gpr[d->rb]); }
#define SPU2_W_TA(name)   static void w_##name(spu2_state* s, const spu2_dec* d) { spu2_op_##name(&s->gpr[d->rt], &s->gpr[d->ra]); }
#define SPU2_W_TABC(name) static void w_##name(spu2_state* s, const spu2_dec* d) { spu2_op_##name(&s->gpr[d->rt], &s->gpr[d->ra], &s->gpr[d->rb], &s->gpr[d->rc]); }
#define SPU2_W_TABK(name)  static void w_##name(spu2_state* s, const spu2_dec* d) { spu2_op_##name(&s->gpr[d->rt], &s->gpr[d->ra], &s->gpr[d->rb], 7u); }
#define SPU2_W_TABCK(name) static void w_##name(spu2_state* s, const spu2_dec* d) { spu2_op_##name(&s->gpr[d->rt], &s->gpr[d->ra], &s->gpr[d->rb], &s->gpr[d->rc], 7u); }
#define SPU2_W_TAI(name)  static void w_##name(spu2_state* s, const spu2_dec* d) { spu2_op_##name(&s->gpr[d->rt], &s->gpr[d->ra], d->imm); }
#define SPU2_W_TI(name)   static void w_##name(spu2_state* s, const spu2_dec* d) { spu2_op_##name(&s->gpr[d->rt], d->imm); }
#define SPU2_OP(name, fmt, opc, kind, rt) SPU2_W_##kind(name)
#include "spu2_optable.inc"
#undef SPU2_OP

typedef void (*spu2_wfn)(spu2_state*, const spu2_dec*);
#define SPU2_F_SPECIAL(name) 0
#define SPU2_F_TAB(name)  w_##name
#define SPU2_F_TA(name)   w_##name
#define SPU2_F_TABC(name) w_##name
#define SPU2_F_TABK(name) w_##name
#define SPU2_F_TABCK(name) w_##name
#define SPU2_F_TAI(name)  w_##name
#define SPU2_F_TI(name)   w_##name
static const struct { const char* name; uint8_t fmt; uint16_t opc; spu2_wfn fn; } s_ops[OP_COUNT] = {
#define SPU2_OP(name, fmt, opc, kind, rt) { #name, F_##fmt, opc, SPU2_F_##kind(name) },
#include "spu2_optable.inc"
#undef SPU2_OP
};

/* 11-bit opcode prefix -> op, filled once */
static uint16_t s_dec[2048];
static int s_dec_ready;
static void spu2_dec_init(void)
{
    static const int bits[] = { 4, 7, 9, 8, 10, 11, 11 };
    for (int i = 0; i < 2048; i++) s_dec[i] = OP_unknown;
    for (int o = 0; o < OP_COUNT; o++) {
        int sh = 11 - bits[s_ops[o].fmt];
        for (int k = 0; k < (1 << sh); k++) s_dec[(s_ops[o].opc << sh) | k] = (uint16_t)o;
    }
    s_dec_ready = 1;
}

static inline int32_t sx(uint32_t v, int bits) { uint32_t m = 1u << (bits - 1); return (int32_t)((v ^ m) - m); }

static void spu2_decode(uint32_t w, uint32_t pc, spu2_dec* d)
{
    if (__builtin_expect(!s_dec_ready, 0)) spu2_dec_init();
    d->op = s_dec[w >> 21];
    d->rt = w & 0x7F; d->ra = (w >> 7) & 0x7F; d->rb = (w >> 14) & 0x7F; d->rc = (w >> 21) & 0x7F;
    d->imm = 0; d->target = 0;
    if (d->op == OP_unknown) return;
    const int32_t i16 = sx((w >> 7) & 0xFFFF, 16);
    switch (s_ops[d->op].fmt) {
    case F_RRR: { uint8_t x = d->rt; d->rt = d->rc; d->rc = x; break; }
    case F_RI18: d->imm = (int32_t)((w >> 7) & 0x3FFFF); break;
    case F_RI16:
        switch (d->op) {
        case OP_lqa: case OP_stqa: d->target = ((uint32_t)(i16 & 0xFFFF) << 2) & 0x3FFF0u; break;
        case OP_lqr: case OP_stqr: d->target = ((uint32_t)(i16 * 4) + pc) & 0x3FFF0u; break;
        case OP_br: case OP_brsl: case OP_brz: case OP_brnz: case OP_brhz: case OP_brhnz:
            d->target = ((uint32_t)(i16 * 4) + pc) & 0x3FFFCu; break;
        case OP_bra: case OP_brasl: d->target = (uint32_t)(i16 * 4) & 0x3FFFCu; break;
        case OP_il: d->imm = i16; break;
        default: d->imm = i16 & 0xFFFF; break;
        }
        break;
    case F_RI10: { int32_t i10 = sx((w >> 14) & 0x3FF, 10); d->imm = (d->op == OP_lqd || d->op == OP_stqd) ? i10 * 16 : i10; break; }
    case F_RI8: d->imm = (int32_t)((w >> 14) & 0xFF); break;
    case F_RI7: d->imm = sx(d->rb, 7); break;
    case F_RR:
        if (d->op == OP_stop || d->op == OP_stopd) d->imm = (int32_t)(w & 0x3FFF);
        else d->imm = (int32_t)((w >> 18) & 3);          /* E and D bits of the indirect branches */
        break;
    }
}

const char* spu2_op_name_at(const uint8_t* ls, uint32_t pc)
{
    spu2_dec d; pc &= 0x3FFFCu;
    uint32_t w = ((uint32_t)ls[pc] << 24) | ((uint32_t)ls[pc + 1] << 16) | ((uint32_t)ls[pc + 2] << 8) | ls[pc + 3];
    spu2_decode(w, pc, &d);
    return d.op == OP_unknown ? "unknown" : s_ops[d.op].name;
}

static inline void spu2_store(spu2_state* s, uint32_t ea, const spu2_v* v)
{
    ea &= 0x3FFF0u;
    if (ea + 16 > s->hull_lo && ea < s->hull_hi) s->code_dirty = 1;
    spu2_op_stq(s->ls, ea, v);
}

uint32_t spu2_interp_step(spu2_state* s)
{
    const uint32_t pc = s->pc & 0x3FFFCu;
    const uint8_t* p = s->ls + pc;
    const uint32_t w = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
    spu2_dec d;
    if (s->icount >= s->budget) { s->pc = pc; return s->exit = SPU2_EXIT_BUDGET; }
    spu2_decode(w, pc, &d);
    s->icount++; s->n_interp++;
    if (d.op != OP_unknown && s_ops[d.op].fn) { s_ops[d.op].fn(s, &d); s->pc = pc + 4; return 0; }

    uint32_t next = pc + 4;
    spu2_v* const T = &s->gpr[d.rt];
    const spu2_v* const A = &s->gpr[d.ra];
    const spu2_v* const B = &s->gpr[d.rb];
#define TAKE_DE() do { if (d.imm & 1) s->int_enable = 1; if (d.imm & 2) s->int_enable = 0; } while (0)
    switch (d.op) {
    case OP_lqd: spu2_op_lqd(T, s->ls, A, d.imm); break;
    case OP_lqx: spu2_op_lqx(T, s->ls, A, B); break;
    case OP_lqa: case OP_lqr: spu2_op_lqa(T, s->ls, d.target); break;
    case OP_stqd: spu2_store(s, spu2_ea_d(A, d.imm), T); break;
    case OP_stqx: spu2_store(s, spu2_ea_x(A, B), T); break;
    case OP_stqa: case OP_stqr: spu2_store(s, d.target, T); break;

    case OP_br: case OP_bra: next = d.target; break;
    case OP_brsl: case OP_brasl: *T = spu2__prefonly(pc + 4); next = d.target; break;
    case OP_brz:   if (spu2_pref(T) == 0) next = d.target; break;
    case OP_brnz:  if (spu2_pref(T) != 0) next = d.target; break;
    case OP_brhz:  if ((spu2_pref(T) & 0xFFFFu) == 0) next = d.target; break;
    case OP_brhnz: if ((spu2_pref(T) & 0xFFFFu) != 0) next = d.target; break;
    case OP_bi:    next = spu2_pref(A) & 0x3FFFCu; TAKE_DE(); break;
    case OP_bisl:  next = spu2_pref(A) & 0x3FFFCu; *T = spu2__prefonly(pc + 4); TAKE_DE(); break;
    case OP_biz:   if (spu2_pref(T) == 0) { next = spu2_pref(A) & 0x3FFFCu; TAKE_DE(); } break;
    case OP_binz:  if (spu2_pref(T) != 0) { next = spu2_pref(A) & 0x3FFFCu; TAKE_DE(); } break;
    case OP_bihz:  if ((spu2_pref(T) & 0xFFFFu) == 0) { next = spu2_pref(A) & 0x3FFFCu; TAKE_DE(); } break;
    case OP_bihnz: if ((spu2_pref(T) & 0xFFFFu) != 0) { next = spu2_pref(A) & 0x3FFFCu; TAKE_DE(); } break;
    case OP_iret:  next = s->srr0 & 0x3FFFCu; TAKE_DE(); break;
    case OP_bisled: {
        uint32_t tgt = spu2_pref(A) & 0x3FFFCu;
        *T = spu2__prefonly(pc + 4);
        s->pc = pc;
        if (spu2_rt_event(s)) { next = tgt; TAKE_DE(); }
        break; }

    case OP_stop: case OP_stopd:
        s->pc = next; s->stop_code = (uint32_t)d.imm; return s->exit = SPU2_EXIT_STOP;
    case OP_heq: case OP_heqi: case OP_hgt: case OP_hgti: case OP_hlgt: case OP_hlgti: {
        const uint32_t a = spu2_pref(A);
        const int reg = (d.op == OP_heq || d.op == OP_hgt || d.op == OP_hlgt);
        const uint32_t rhs = reg ? spu2_pref(B) : (uint32_t)d.imm;
        const int hit = (d.op == OP_heq || d.op == OP_heqi) ? (a == rhs)
                      : (d.op == OP_hgt || d.op == OP_hgti) ? ((int32_t)a > (int32_t)rhs) : (a > rhs);
        if (hit) { s->pc = pc; s->stop_code = 0x1000; return s->exit = SPU2_EXIT_HALT; }
        break; }

    case OP_rdch: {
        spu2_v out = { 0, 0, 0, 0 };
        s->pc = pc; spu2_rt_rdch(s, d.ra, &out);
        if (s->exit) { s->icount--; return s->exit; }
        *T = out; break; }
    case OP_wrch: {
        spu2_v in = *T;
        s->pc = pc; spu2_rt_wrch(s, d.ra, &in);
        if (s->exit) { s->icount--; return s->exit; }
        break; }
    case OP_rchcnt: {
        s->pc = pc;
        uint32_t n = spu2_rt_rchcnt(s, d.ra);
        if (s->exit) { s->icount--; return s->exit; }
        *T = spu2__prefonly(n); break; }

    case OP_nop: case OP_lnop: case OP_sync: case OP_dsync: case OP_hbr: case OP_hbra: case OP_hbrr:
    case OP_mtspr: case OP_fscrwr: break;
    case OP_dfa: spu2_rt_dp(0, T, A, B); break;
    case OP_dfs: spu2_rt_dp(1, T, A, B); break;
    case OP_dfm: spu2_rt_dp(2, T, A, B); break;
    case OP_dfma: spu2_rt_dp(3, T, A, B); break;
    case OP_dfms: spu2_rt_dp(4, T, A, B); break;
    case OP_dfnms: spu2_rt_dp(5, T, A, B); break;
    case OP_dfnma: spu2_rt_dp(6, T, A, B); break;
    case OP_mfspr: case OP_fscrrd: *T = (spu2_v){ 0, 0, 0, 0 }; break;

    default:
        s->pc = pc; return s->exit = SPU2_EXIT_TRAP;
    }
    s->pc = next;
    return 0;
}

uint32_t spu2_run_interp(spu2_state* s)
{
    unsigned csr = spu2_fpmode_enter();
    s->exit = SPU2_EXIT_NONE;
    for (;;) {
        while (!spu2_interp_step(s)) { }
        if (s->exit == SPU2_EXIT_STOP && s->env && s->env->stop) {
            s->env->stop(s, s->stop_code);
            if (!s->exit) continue;
        }
        break;
    }
    spu2_fpmode_leave(csr);
    return s->exit;
}
