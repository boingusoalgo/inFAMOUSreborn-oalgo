/*
 * ps3recomp - RSX Vertex Program (NV40 ISA) -> HLSL decompiler
 *
 * See rsx_vp_decompiler.h. The 4-word instruction encoding (D0..D3 fields,
 * source operand layout, opcode numbers) follows the public NV40 vertex
 * program layout as documented in the NV_vertex_program3 extension spec and
 * the envytools rnndb; RPCS3 was consulted as a READ-ONLY semantics oracle
 * for the field positions and the dest-write rules (no code copied).
 *
 * Field facts used (verified against the oracle 2026-07-03):
 *   D0: mask_w/z/y/x pairs [2:9] are the CC swizzle, cond [10:12],
 *       cond_test_enable [13], dst_tmp [15:20], src0/1/2_abs [21:23],
 *       addr_reg_sel [24], saturate [26], vec_result [30]
 *   D1: src0h [0:7], input_src [8:11], const_src [12:21],
 *       vec_opcode [22:26], sca_opcode [27:31]
 *   D2: src2h [0:5], src1 [6:22], src0l [23:31]
 *   D3: end [0], index_const [1], dst [2:6], sca_dst_tmp [7:12],
 *       vec_writemask w/z/y/x [13:16], sca_writemask w/z/y/x [17:20],
 *       src2l [21:31]
 *   SRC (17 bits): reg_type [0:1] (1 = temp, 2 = input, 3 = constant),
 *       tmp_src [2:7], swz w/z/y/x [8:15] (2 bits each), neg [16]
 *   Dest rules: the VEC result goes to output o[D3.dst] when D0.vec_result
 *       (dst 0x1F = none) AND to temp r[D0.dst_tmp] (0x3F = none); the SCA
 *       result goes to o[D3.dst] when !D0.vec_result, else to
 *       r[D3.sca_dst_tmp]. The SCA unit reads SRC2.
 *   VEC ADD reads src0 + src2 (not src1).
 *   Output register map: o0 = HPOS, o1 = COL0, o2 = COL1, o3/o4 = back-face
 *       colors, o5.x = FOG, o6 = point size / TEX9, o7..o14 = TEX0..7,
 *       o15 = TEX8. Unwritten outputs default to (0,0,0,1).
 */
#include "rsx_vp_decompiler.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

/* ---- little-endian word read (RPCS3-capture native order) --------------- */
static u32 rd_le(const u8* p)
{ return (u32)p[0] | ((u32)p[1]<<8) | ((u32)p[2]<<16) | ((u32)p[3]<<24); }

/* ---- opcode names ------------------------------------------------------ */
const char* rsx_vp_vec_name(u32 op)
{
    static const char* n[] = {"NOP","MOV","MUL","ADD","MAD","DP3","DPH","DP4",
        "DST","MIN","MAX","SLT","SGE","ARL","FRC","FLR","SEQ","SFL","SGT","SLE",
        "SNE","STR","SSG","?","?","TXL"};
    return op < 26 ? n[op] : "?";
}
const char* rsx_vp_sca_name(u32 op)
{
    static const char* n[] = {"NOP","MOV","RCP","RCC","RSQ","EXP","LOG","LIT",
        "BRA","BRI","CAL","CLI","RET","LG2","EX2","SIN","COS","BRB","CLB","PSH","POP"};
    return op < 21 ? n[op] : "?";
}

u32 rsx_vp_program_size_instrs(const u8* ucode, u32 max_bytes)
{
    if (!ucode) return 0;
    u32 off = 0, instrs = 0;
    while (off + 16 <= max_bytes) {
        u32 d3 = rd_le(ucode + off + 12);
        instrs++;
        off += 16;
        if (d3 & 1u) return instrs;   /* D3.end */
    }
    return 0;
}

/* ---- output appender --------------------------------------------------- */
typedef struct { char* p; u32 cap; u32 len; int overflow; } Out;
static void emit(Out* o, const char* s)
{
    u32 n = (u32)strlen(s);
    if (o->len + n + 1 > o->cap) { o->overflow = 1; return; }
    memcpy(o->p + o->len, s, n); o->len += n; o->p[o->len] = '\0';
}

/* ---- source operand ---------------------------------------------------- */
static const char SWZ[4] = {'x','y','z','w'};

/* Build the HLSL expression for one 17-bit source field.
 * reg_type: 1 = temp r[], 2 = input v[], 3 = constant vp_c[]. */
static void emit_src(u32 src, int is_abs, u32 input_src, u32 const_src,
                     int index_const, u32 addr_sel, u32 addr_swz,
                     char* buf, u32 bufsz)
{
    u32 reg_type = src & 3;
    u32 tmp_src  = (src >> 2) & 0x3F;
    u32 sw = (src >> 8) & 3, sz = (src >> 10) & 3;
    u32 sy = (src >> 12) & 3, sx = (src >> 14) & 3;
    int neg = (src >> 16) & 1;

    char base[64];
    switch (reg_type) {
    case 2:  snprintf(base, sizeof(base), "v[%u]", input_src & 15); break;
    case 3:
        if (index_const)
            snprintf(base, sizeof(base), "vp_c[(%uu + a%u.%c) & 511u]",
                     const_src, addr_sel & 1, SWZ[addr_swz & 3]);
        else
            snprintf(base, sizeof(base), "vp_c[%u]", const_src & 511);
        break;
    default: snprintf(base, sizeof(base), "r[%u]", tmp_src & 31); break;
    }

    char swz[8];
    swz[0]='.'; swz[1]=SWZ[sx]; swz[2]=SWZ[sy]; swz[3]=SWZ[sz]; swz[4]=SWZ[sw]; swz[5]='\0';

    const char* pre = neg ? "-" : "";
    if (is_abs) snprintf(buf, bufsz, "%sabs(%s)%s", pre, base, swz);
    else        snprintf(buf, bufsz, "%s(%s)%s", pre, base, swz);
}

/* writemask string from 4 bits (x,y,z,w order) -> "xyzw" subset */
static void mask_str(int mx,int my,int mz,int mw, char* m)
{
    int i=0;
    if (mx) m[i++]='x';
    if (my) m[i++]='y';
    if (mz) m[i++]='z';
    if (mw) m[i++]='w';
    m[i]='\0';
}

/* Emit "    dst.mask = _v.mask;" (skips when mask empty). */
static void emit_store(Out* b, const char* dst_fmt, u32 idx, const char* m)
{
    if (!m[0]) return;
    char line[96];
    char dst[32];
    snprintf(dst, sizeof(dst), dst_fmt, idx);
    snprintf(line, sizeof(line), "        %s.%s = _v.%s;\n", dst, m, m);
    emit(b, line);
}

/* ---- flow control -------------------------------------------------------- */
#define RSX_VP_MAX_INSTR 512

static u32 s_vp_branch_base = 0;   /* VP slot the program being decompiled starts at */
void rsx_vp_set_branch_base(u32 start_slot) { s_vp_branch_base = start_slot; }

/* BRA BRI CAL CLI RET BRB CLB (scalar opcodes). */
static int vp_is_flow(u32 sca_op)
{
    return sca_op == 0x08 || sca_op == 0x09 || sca_op == 0x0A || sca_op == 0x0B ||
           sca_op == 0x0C || sca_op == 0x11 || sca_op == 0x12;
}

/* Branch target (NV40 layout, RPCS3 as oracle): D0[23] << 9 | D2[0:5] << 3 |
 * D3[29:31], an absolute VP slot; made relative to the program start. */
static u32 vp_branch_target(u32 d0, u32 d2, u32 d3)
{
    const u32 t = (((d0 >> 23) & 1u) << 9) | ((d2 & 0x3Fu) << 3) | ((d3 >> 29) & 7u);
    return t >= s_vp_branch_base ? t - s_vp_branch_base : t;
}

/* Condition-code state for one instruction (D0). The NV40 VP has two CC
 * registers; a write under cond-test lands only in the components whose
 * CC component (through the D0 CC swizzle) compares true against zero.
 * cond: 0 = never, 1 LT, 2 EQ, 3 LE, 4 GT, 5 NE, 6 GE, 7 = always. */
typedef struct { int test; u32 cond, sel; char swz[4]; } CondCtx;

/* Emit the store, predicated per component when a cond test is active. */
static void emit_store_cc(Out* b, const char* dst_fmt, u32 idx, const char* m, const CondCtx* cc)
{
    if (!cc->test) { emit_store(b, dst_fmt, idx, m); return; }
    if (cc->cond == 0) return;                      /* FL: never writes */
    static const char* cmp[8] = { 0, "<", "==", "<=", ">", "!=", ">=", 0 };
    char dst[32];
    snprintf(dst, sizeof(dst), dst_fmt, idx);
    for (const char* c = m; *c; c++) {
        const int ci = (*c == 'x') ? 0 : (*c == 'y') ? 1 : (*c == 'z') ? 2 : 3;
        char line[160];
        snprintf(line, sizeof(line), "        if (cc[%u].%c %s 0.0) %s.%c = _v.%c;\n",
                 cc->sel, cc->swz[ci], cmp[cc->cond], dst, *c, *c);
        emit(b, line);
    }
}

static u32 vec_source_use(u32 op, int* exact)
{
    switch (op) {
    case 0x00: return 0;       /* NOP */
    case 0x01: return 1u;      /* src0 */
    case 0x02: return 3u;      /* src0, src1 */
    case 0x03: return 5u;      /* src0, src2 */
    case 0x04: return 7u;      /* src0, src1, src2 */
    case 0x05: case 0x06: case 0x07: case 0x08:
    case 0x09: case 0x0A: case 0x0B: case 0x0C:
    case 0x10: case 0x12: case 0x13: case 0x14:
        return 3u;             /* src0, src1 */
    case 0x0D: case 0x0E: case 0x0F: case 0x16: case 0x19:
        return 1u;             /* src0 */
    case 0x11: case 0x15:
        return 0;              /* source-independent constants */
    default:
        *exact = 0;
        return 0;
    }
}

static u32 sca_source_use(u32 op, int* exact)
{
    switch (op) {
    case 0x00:
        return 0;
    case 0x01: case 0x02: case 0x03: case 0x04:
    case 0x05: case 0x06: case 0x07:
    case 0x0D: case 0x0E: case 0x0F: case 0x10:
        return 4u;             /* scalar ALU reads src2 */
    default:
        /* Flow control and currently unsupported scalar opcodes make a
         * narrowed data-flow result unsafe. */
        *exact = 0;
        return 0;
    }
}

int rsx_vp_analyze_inputs(const u8* ucode, u32 max_bytes,
                          rsx_vp_input_analysis* analysis)
{
    if (!ucode || !analysis) return -1;
    analysis->input_mask = 0;
    analysis->exact = 1;
    u32 off = 0;
    int instrs = 0;
    int ended = 0;
    while (off + 16 <= max_bytes) {
        const u32 d1 = rd_le(ucode + off + 4);
        const u32 d2 = rd_le(ucode + off + 8);
        const u32 d3 = rd_le(ucode + off + 12);
        off += 16;
        instrs++;

        const u32 vec_op = (d1 >> 22) & 0x1F;
        const u32 sca_op = (d1 >> 27) & 0x1F;
        const u32 input_src = (d1 >> 8) & 0xF;
        const u32 src0 = ((d2 >> 23) & 0x1FF) | ((d1 & 0xFF) << 9);
        const u32 src1 = (d2 >> 6) & 0x1FFFF;
        const u32 src2 = ((d3 >> 21) & 0x7FF) | ((d2 & 0x3F) << 11);
        const u32 sources[3] = {src0, src1, src2};
        const int vec_writes = ((d3 >> 13) & 0xFu) != 0;
        const int sca_writes = ((d3 >> 17) & 0xFu) != 0;
        u32 use = 0;
        if (vec_writes && vec_op)
            use |= vec_source_use(vec_op, &analysis->exact);
        if (sca_writes && sca_op)
            use |= sca_source_use(sca_op, &analysis->exact);
        for (u32 source = 0; source < 3; source++)
            if ((use & (1u << source)) && (sources[source] & 3u) == 2u)
                analysis->input_mask |= 1u << input_src;

        if (d3 & 1u) {
            ended = 1;
            break;
        }
    }
    if (!ended) {
        analysis->input_mask = 0xFFFFu;
        analysis->exact = 0;
        return -1;
    }
    if (!analysis->exact)
        analysis->input_mask = 0xFFFFu;
    return instrs;
}

static int rsx_vp_decompile_impl(
    const u8* ucode, u32 max_bytes, u32 vtex_mask, int compact_inputs,
    u32 input_mask, char* out, u32 out_size);

int rsx_vp_decompile(const u8* ucode, u32 max_bytes, char* out, u32 out_size)
{
    return rsx_vp_decompile_ex(ucode, max_bytes, 0u, out, out_size);
}

int rsx_vp_decompile_ex(const u8* ucode, u32 max_bytes, u32 vtex_mask,
                        char* out, u32 out_size)
{
    return rsx_vp_decompile_impl(
        ucode, max_bytes, vtex_mask, 0, 0xFFFFu, out, out_size);
}

int rsx_vp_decompile_compact_ex(
    const u8* ucode, u32 max_bytes, u32 vtex_mask, u32 input_mask,
    char* out, u32 out_size)
{
    rsx_vp_input_analysis analysis;
    if (rsx_vp_analyze_inputs(ucode, max_bytes, &analysis) < 0 ||
        !analysis.exact ||
        (analysis.input_mask & ~(input_mask & 0xFFFFu)) != 0)
        input_mask = 0xFFFFu;
    else
        input_mask = analysis.input_mask;
    return rsx_vp_decompile_impl(
        ucode, max_bytes, vtex_mask, 1, input_mask, out, out_size);
}

static int rsx_vp_decompile_impl(
    const u8* ucode, u32 max_bytes, u32 vtex_mask, int compact_inputs,
    u32 input_mask, char* out, u32 out_size)
{
    if (!ucode || !out || out_size < 256) return -1;

    /* Body is built first, preamble/epilogue wrap it. */
    static char body[192 * 1024];
    Out b = { body, sizeof(body), 0, 0 };
    body[0] = '\0';

    int n_cond_skipped = 0, n_flow_skipped = 0;

    /* Flow control (BRI/CAL/CLI/RET...). It carries no write mask, so it was
     * dropped and every block ran straight through: a lit shader that
     * branches around its lighting when lighting is off (@20 -> 134 on
     * cc.y == 0 in Tornado Outbreak's UI/particle shader) zeroed its colour
     * and summed no lights -- black text, black smoke, black leaves.
     *
     * A branching program is emitted as a block state machine: leaders are
     * the entry, every branch target and the instruction after every branch;
     * each block is "if (_pc == N) { ... _pc = next-or-target; }" inside a
     * bounded loop, with a small call stack for CAL/RET. Branch-free programs
     * are emitted exactly as before. Targets are VP slot addresses; the slot
     * the program starts at comes from rsx_vp_set_branch_base(). */
    static u8 leader[RSX_VP_MAX_INSTR + 1];
    memset(leader, 0, sizeof leader);
    int has_flow = 0;
    {
        u32 o2 = 0; int k = 0;
        while (o2 + 16 <= max_bytes && k < RSX_VP_MAX_INSTR) {
            const u32 e0 = rd_le(ucode + o2), e1 = rd_le(ucode + o2 + 4);
            const u32 e2 = rd_le(ucode + o2 + 8), e3 = rd_le(ucode + o2 + 12);
            const u32 so = (e1 >> 27) & 0x1F;
            if (vp_is_flow(so)) {
                has_flow = 1;
                const u32 t = vp_branch_target(e0, e2, e3);
                if (t < RSX_VP_MAX_INSTR) leader[t] = 1;
                leader[k + 1] = 1;
            }
            k++; o2 += 16;
            if (e3 & 1u) break;
        }
        leader[0] = 1;
    }
    int block_open = 0;

    u32 off = 0; int instrs = 0;
    while (off + 16 <= max_bytes) {
        u32 d0 = rd_le(ucode+off+0), d1 = rd_le(ucode+off+4);
        u32 d2 = rd_le(ucode+off+8), d3 = rd_le(ucode+off+12);
        if (has_flow && instrs < RSX_VP_MAX_INSTR && leader[instrs]) {
            char line[64];
            if (block_open) {
                snprintf(line, sizeof line, "        _pc = %d;\n    }\n", instrs);
                emit(&b, line);
            }
            snprintf(line, sizeof line, "    if (_pc == %d) {\n", instrs);
            emit(&b, line);
            block_open = 1;
        }
        off += 16; instrs++;

        u32 vec_op = (d1 >> 22) & 0x1F;
        u32 sca_op = (d1 >> 27) & 0x1F;
        u32 input_src = (d1 >> 8) & 0xF;
        u32 const_src = (d1 >> 12) & 0x3FF;
        int index_const = (d3 >> 1) & 1;

        /* assemble the three 17-bit source fields */
        u32 src0 = ((d2 >> 23) & 0x1FF) | ((d1 & 0xFF) << 9);
        u32 src1 = (d2 >> 6) & 0x1FFFF;
        u32 src2 = ((d3 >> 21) & 0x7FF) | ((d2 & 0x3F) << 11);
        int a0 = (d0 >> 21) & 1, a1 = (d0 >> 22) & 1, a2 = (d0 >> 23) & 1;
        u32 addr_sel = (d0 >> 24) & 1;
        u32 addr_swz = d0 & 3;
        int saturate = (d0 >> 26) & 1;
        int cond_test = (d0 >> 13) & 1;
        u32 cond = (d0 >> 10) & 7;

        char A[96], B[96], C[96];
        emit_src(src0, a0, input_src, const_src, index_const, addr_sel, addr_swz, A, sizeof(A));
        emit_src(src1, a1, input_src, const_src, index_const, addr_sel, addr_swz, B, sizeof(B));
        emit_src(src2, a2, input_src, const_src, index_const, addr_sel, addr_swz, C, sizeof(C));

        u32 dst_tmp     = (d0 >> 15) & 0x3F;
        u32 dst_out     = (d3 >> 2) & 0x1F;
        u32 sca_dst_tmp = (d3 >> 7) & 0x3F;
        int vec_result  = (d0 >> 30) & 1;

        int vmx=(d3>>16)&1, vmy=(d3>>15)&1, vmz=(d3>>14)&1, vmw=(d3>>13)&1;
        int smx=(d3>>20)&1, smy=(d3>>19)&1, smz=(d3>>18)&1, smw=(d3>>17)&1;

        /* Condition codes (D0: CC swizzle [2:9], cond [10:12], test [13],
         * update-enable [14] and [29], CC register select [25]). They were
         * not modeled: every predicated write ran unconditionally and every
         * CC-only write was dropped. Tornado Outbreak's UI shader replaces
         * the vertex colour with a material constant under a CC test, so its
         * text took that constant's alpha of 0 and the alpha test discarded
         * every glyph. */
        CondCtx cc = { cond_test && cond != 7, cond, (d0 >> 25) & 1, {0} };
        cc.swz[0] = SWZ[(d0 >> 8) & 3]; cc.swz[1] = SWZ[(d0 >> 6) & 3];
        cc.swz[2] = SWZ[(d0 >> 4) & 3]; cc.swz[3] = SWZ[(d0 >> 2) & 3];
        const int cc_update = ((d0 >> 14) & 1) && ((d0 >> 29) & 1);
        if (cc.test) n_cond_skipped++;

        /* ---- vector ALU ---- */
        if ((vmx|vmy|vmz|vmw) && vec_op != 0x00) {
            char rhs[512];
            int handled = 1;
            switch (vec_op) {
            case 0x01: snprintf(rhs,sizeof rhs,"%s",A); break;                 /* MOV */
            case 0x02: snprintf(rhs,sizeof rhs,"vp_mul((%s),(%s))",A,B); break;  /* MUL */
            case 0x03: snprintf(rhs,sizeof rhs,"(%s)+(%s)",A,C); break;        /* ADD: src0 + src2 */
            case 0x04: snprintf(rhs,sizeof rhs,"vp_mul((%s),(%s))+(%s)",A,B,C); break; /* MAD */
            case 0x05: snprintf(rhs,sizeof rhs,"vp_dot3((%s),(%s))",A,B); break; /* DP3 */
            case 0x06: snprintf(rhs,sizeof rhs,"(vp_dot3((%s),(%s))+(%s).w)",A,B,B); break; /* DPH */
            case 0x07: snprintf(rhs,sizeof rhs,"vp_dot4((%s),(%s))",A,B); break; /* DP4 */
            case 0x08: snprintf(rhs,sizeof rhs,"float4(1,(%s).y*(%s).y,(%s).z,(%s).w)",A,B,A,B); break; /* DST */
            case 0x09: snprintf(rhs,sizeof rhs,"min((%s),(%s))",A,B); break;   /* MIN */
            case 0x0A: snprintf(rhs,sizeof rhs,"max((%s),(%s))",A,B); break;   /* MAX */
            case 0x0B: snprintf(rhs,sizeof rhs,"(float4)((%s)<(%s))",A,B); break;  /* SLT */
            case 0x0C: snprintf(rhs,sizeof rhs,"(float4)((%s)>=(%s))",A,B); break; /* SGE */
            case 0x0E: snprintf(rhs,sizeof rhs,"frac(%s)",A); break;           /* FRC */
            case 0x0F: snprintf(rhs,sizeof rhs,"floor(%s)",A); break;          /* FLR */
            case 0x10: snprintf(rhs,sizeof rhs,"(float4)((%s)==(%s))",A,B); break; /* SEQ */
            case 0x11: snprintf(rhs,sizeof rhs,"(float4)0"); break;            /* SFL */
            case 0x12: snprintf(rhs,sizeof rhs,"(float4)((%s)>(%s))",A,B); break;  /* SGT */
            case 0x13: snprintf(rhs,sizeof rhs,"(float4)((%s)<=(%s))",A,B); break; /* SLE */
            case 0x14: snprintf(rhs,sizeof rhs,"(float4)((%s)!=(%s))",A,B); break; /* SNE */
            case 0x15: snprintf(rhs,sizeof rhs,"float4(1,1,1,1)"); break;      /* STR */
            case 0x16: snprintf(rhs,sizeof rhs,"sign(%s)",A); break;           /* SSG */
            case 0x19: {
                const u32 tex_unit = (d2 >> 8) & 3u;
                if ((vtex_mask >> tex_unit) & 1u)
                    snprintf(rhs, sizeof rhs,
                        "rsx_vtex%u.SampleLevel(rsx_vsamp%u, (%s).xy, 0.0)",
                        tex_unit, tex_unit, A);
                else
                    snprintf(rhs, sizeof rhs, "float4(0,0,0,0)");
                break;
            }
            case 0x0D: /* ARL: address register load, rounds down */
                if (vmx|vmy|vmz|vmw) {
                    char m[6]; mask_str(vmx,vmy,vmz,vmw,m);
                    char line[256];
                    snprintf(line,sizeof line,
                        "    { int4 _a = (int4)floor(%s); a%u.%s = _a.%s; }\n",
                        A, addr_sel, m, m);
                    emit(&b, line);
                }
                handled = 0;
                break;
            default:
                n_flow_skipped++;
                emit(&b, "    /* TODO: unhandled VP vec op */\n");
                handled = 0;
                break;
            }

            if (handled) {
                char m[6]; mask_str(vmx,vmy,vmz,vmw,m);
                char line[600];
                snprintf(line,sizeof line,"    { float4 _v = (float4)(%s);%s\n",
                         rhs, saturate ? " _v = saturate(_v);" : "");
                emit(&b, line);
                if (vec_result && dst_out != 0x1F)
                    emit_store_cc(&b, "o[%u]", dst_out & 15, m, &cc);
                if (dst_tmp != 0x3F)
                    emit_store_cc(&b, "r[%u]", dst_tmp & 31, m, &cc);
                if (cc_update)
                    emit_store_cc(&b, "cc[%u]", cc.sel, m, &cc);
                emit(&b, "    }\n");
            }
        }

        /* Flow control has no write mask, so the ALU path below skips it
         * silently. Mark it, with the decoded target, so a dump shows where a
         * program branches. */
        char flow_term[256] = "";
        if (vp_is_flow(sca_op)) {
            const u32 tgt = vp_branch_target(d0, d2, d3);
            char line[160];
            snprintf(line, sizeof line, "    /* FLOW %s @%d -> %u cond=%u test=%d swz=%c%c%c%c */\n",
                     rsx_vp_sca_name(sca_op), instrs - 1, tgt, cond, cond_test,
                     SWZ[(d0 >> 8) & 3], SWZ[(d0 >> 6) & 3], SWZ[(d0 >> 4) & 3], SWZ[(d0 >> 2) & 3]);
            emit(&b, line);
            /* The condition applies whether or not cond_test is set: every
             * branch in these programs has test=0 with a real cond. */
            static const char* cmp[8] = { 0, "<", "==", "<=", ">", "!=", ">=", 0 };
            char c[48];
            if (cond == 7)      snprintf(c, sizeof c, "true");
            else if (cond == 0) snprintf(c, sizeof c, "false");
            else snprintf(c, sizeof c, "(cc[%u].%c %s 0.0)", (d0 >> 25) & 1,
                          SWZ[(d0 >> 8) & 3], cmp[cond]);
            const int next = instrs;
            if (sca_op == 0x09 || sca_op == 0x08)          /* BRI, BRA */
                snprintf(flow_term, sizeof flow_term, "        _pc = %s ? %u : %d;\n", c, tgt, next);
            else if (sca_op == 0x0A || sca_op == 0x0B)     /* CAL, CLI */
                snprintf(flow_term, sizeof flow_term,
                         "        if (%s) { _cs[_csp] = %d; _csp = min(_csp + 1, 7); _pc = %u; } else _pc = %d;\n",
                         c, next, tgt, next);
            else if (sca_op == 0x0C)                       /* RET */
                snprintf(flow_term, sizeof flow_term,
                         "        if (%s) { if (_csp > 0) { _csp--; _pc = _cs[_csp]; } else _pc = -1; } else _pc = %d;\n",
                         c, next);
            else {                                         /* BRB/CLB: boolean-register branches */
                n_flow_skipped++;
                snprintf(flow_term, sizeof flow_term,
                         "        _pc = %d; /* TODO: %s not modelled */\n", next, rsx_vp_sca_name(sca_op));
            }
        }
        /* ---- scalar ALU (reads SRC2) ---- */
        if ((smx|smy|smz|smw) && sca_op != 0x00) {
            char rhs[256];
            switch (sca_op) {
            case 0x01: snprintf(rhs,sizeof rhs,"%s",C); break;                /* MOV */
            case 0x02: snprintf(rhs,sizeof rhs,"(1.0/(%s).x)",C); break;      /* RCP */
            case 0x03: snprintf(rhs,sizeof rhs,"clamp(1.0/(%s).x, 5.42101e-20, 1.884467e19)",C); break; /* RCC */
            case 0x04: snprintf(rhs,sizeof rhs,"rsqrt(max(abs((%s).x), 1e-10))",C); break; /* RSQ */
            case 0x05: snprintf(rhs,sizeof rhs,"exp2((%s).x)",C); break;      /* EXP */
            case 0x06: snprintf(rhs,sizeof rhs,"log2(max(abs((%s).x), 1e-10))",C); break; /* LOG */
            case 0x0D: snprintf(rhs,sizeof rhs,"log2(max(abs((%s).x), 1e-10))",C); break; /* LG2 */
            case 0x0E: snprintf(rhs,sizeof rhs,"exp2((%s).x)",C); break;      /* EX2 */
            case 0x0F: snprintf(rhs,sizeof rhs,"sin((%s).x)",C); break;       /* SIN */
            case 0x10: snprintf(rhs,sizeof rhs,"cos((%s).x)",C); break;       /* COS */
            case 0x07: /* LIT: (1, max(s.x,0), s.x>0 ? 2^(s.w*log2(max(s.y,eps))) : 0, 1) */
                snprintf(rhs,sizeof rhs,
                    "float4(1.0, max((%s).x, 0.0), ((%s).x > 0.0) ? "
                    "exp2(clamp((%s).w, -127.996, 127.996) * log2(max((%s).y, 1e-10))) : 0.0, 1.0)",
                    C, C, C, C);
                break;
            default:
                n_flow_skipped++;
                emit(&b, "    /* TODO: VP flow-control op skipped */\n");
                rhs[0]='\0';
                break;
            }
            if (rhs[0]) {
                char m[6]; mask_str(smx,smy,smz,smw,m);
                char line[600];
                snprintf(line,sizeof line,"    { float4 _v = (float4)(%s);%s\n",
                         rhs, saturate ? " _v = saturate(_v);" : "");
                emit(&b, line);
                /* SCA writes the output register when the VEC unit does not
                 * own it; otherwise it targets its own temp. */
                if (!vec_result && dst_out != 0x1F)
                    emit_store_cc(&b, "o[%u]", dst_out & 15, m, &cc);
                if (sca_dst_tmp != 0x3F)
                    emit_store_cc(&b, "r[%u]", sca_dst_tmp & 31, m, &cc);
                emit(&b, "    }\n");
            }
        }

        if (has_flow && flow_term[0]) {
            emit(&b, flow_term);
            emit(&b, "    }\n");
            block_open = 0;
        }
        if (d3 & 1u) break; /* end */
    }
    if (block_open) emit(&b, "        _pc = -1;\n    }\n");

    if (b.overflow) return -1;

    /* ---- assemble full shader ---- */
    Out o = { out, out_size, 0, 0 };
    if (!compact_inputs) {
        emit(&o,
            /* All 16 RSX vertex attributes arrive as float4 (the harness
             * fetches and converts them on the CPU). */
            "struct VSInput {\n"
            "    float4 a0:ATTR0;  float4 a1:ATTR1;  float4 a2:ATTR2;  float4 a3:ATTR3;\n"
            "    float4 a4:ATTR4;  float4 a5:ATTR5;  float4 a6:ATTR6;  float4 a7:ATTR7;\n"
            "    float4 a8:ATTR8;  float4 a9:ATTR9;  float4 a10:ATTR10; float4 a11:ATTR11;\n"
            "    float4 a12:ATTR12; float4 a13:ATTR13; float4 a14:ATTR14; float4 a15:ATTR15;\n"
            "};\n");
    } else {
        emit(&o, "struct VSInput {\n");
        if (!(input_mask & 0xFFFFu))
            emit(&o, "    uint vertex_id:SV_VertexID;\n");
        for (u32 attr = 0; attr < 16; attr++) {
            if (!(input_mask & (1u << attr))) continue;
            char declaration[64];
            snprintf(declaration, sizeof(declaration),
                     "    float4 a%u:ATTR%u;\n", attr, attr);
            emit(&o, declaration);
        }
        emit(&o, "};\n");
    }
    emit(&o,
        "struct VSOutput {\n"
        "    float4 pos:SV_Position; float4 col0:COLOR0; float4 col1:COLOR1;\n"
        "    float4 fog:FOG;\n"
        "    float4 t0:TEXCOORD0; float4 t1:TEXCOORD1; float4 t2:TEXCOORD2; float4 t3:TEXCOORD3;\n"
        "    float4 t4:TEXCOORD4; float4 t5:TEXCOORD5; float4 t6:TEXCOORD6; float4 t7:TEXCOORD7;\n"
        "};\n"
        /* b0: 512 vec4 transform constants + the RSX viewport transform,
         * pre-mapped by the harness to D3D clip space:
         *   ndc.xyz = clip.xyz * vp_posscale.xyz + clip.w * vp_posoffset.xyz */
        "cbuffer VPConst : register(b0) {\n"
        "    float4 vp_c[512];\n"
        "    float4 vp_posscale;\n"
        "    float4 vp_posoffset;\n"
        "};\n"
        /* NV vertex programs multiply by the legacy rule: 0 times anything,
         * INF and NaN included, is 0. IEEE gives NaN, and one RCP of a zero
         * distance then poisons a whole lighting sum -- Tornado Outbreak's UI
         * text came out NaN, which the FP's NaN guard turned into black. */
        /* Scalar logic per component: glslang's HLSL front end (the Metal
         * path) does not take || on vectors. */
        "float vp_mul1(float a, float b) { return (a == 0.0 || b == 0.0) ? 0.0 : a * b; }\n"
        "float4 vp_mul(float4 a, float4 b) { return float4(vp_mul1(a.x, b.x), vp_mul1(a.y, b.y),"
        " vp_mul1(a.z, b.z), vp_mul1(a.w, b.w)); }\n"
        "float vp_dot3(float4 a, float4 b) { float4 m = vp_mul(a, b); return m.x + m.y + m.z; }\n"
        "float vp_dot4(float4 a, float4 b) { float4 m = vp_mul(a, b); return m.x + m.y + m.z + m.w; }\n");

    for (u32 vtu = 0; vtu < 4; vtu++) {
        if (!((vtex_mask >> vtu) & 1u)) continue;
        char decl[128];
        snprintf(decl, sizeof(decl),
            "Texture2D rsx_vtex%u : register(t%u);\n"
            "SamplerState rsx_vsamp%u : register(s%u);\n",
            vtu, 16u + vtu, vtu, vtu);
        emit(&o, decl);
    }

    emit(&o, "VSOutput main(VSInput input) {\n");
    if (!compact_inputs) {
        emit(&o,
            "    float4 v[16];\n"
            "    v[0]=input.a0;  v[1]=input.a1;  v[2]=input.a2;  v[3]=input.a3;\n"
            "    v[4]=input.a4;  v[5]=input.a5;  v[6]=input.a6;  v[7]=input.a7;\n"
            "    v[8]=input.a8;  v[9]=input.a9;  v[10]=input.a10; v[11]=input.a11;\n"
            "    v[12]=input.a12; v[13]=input.a13; v[14]=input.a14; v[15]=input.a15;\n");
    } else {
        emit(&o,
            "    float4 v[16];\n"
            "    [unroll] for (int _k=0;_k<16;_k++) v[_k]=float4(0,0,0,1);\n");
        for (u32 attr = 0; attr < 16; attr++) {
            if (!(input_mask & (1u << attr))) continue;
            char assignment[64];
            snprintf(assignment, sizeof(assignment),
                     "    v[%u]=input.a%u;\n", attr, attr);
            emit(&o, assignment);
        }
    }
    emit(&o,
        "    float4 r[32]; float4 o[16];\n"
        "    [unroll] for (int _i=0;_i<32;_i++) r[_i]=(float4)0;\n"
        "    [unroll] for (int _j=0;_j<16;_j++) o[_j]=float4(0,0,0,1);\n"
        "    int4 a0 = (int4)0; int4 a1 = (int4)0;\n"
        "    float4 cc[2]; cc[0] = (float4)0; cc[1] = (float4)0;\n");

    if (has_flow) {
        /* VP_FLOW_ITERS=<n>: cap on state-machine steps per vertex (default
         * 16384). A branch whose condition we model wrong spins to the cap on
         * EVERY vertex; on a big frame that is a GPU timeout (DEVICE_HUNG,
         * inFamous 2026-10-04). Lower it to test that theory. */
        static int s_iters = -1;
        if (s_iters < 0) { const char* e = getenv("VP_FLOW_ITERS");
                           s_iters = (e && atoi(e) > 0) ? atoi(e) : 16384; }
        { static int n = 0; if ((n < 16 && n++ < 16))
            fprintf(stderr, "[VP] flow-control program (%d instrs) -> state machine, cap %d steps/vertex\n",
                    instrs, s_iters); }
        char loop_head[160];
        snprintf(loop_head, sizeof loop_head,
                 "    int _pc = 0; int _cs[8]; int _csp = 0;\n"
                 "    [loop] for (int _it = 0; _it < %d && _pc >= 0; _it++) {\n", s_iters);
        emit(&o, loop_head);
    }
    emit(&o, body);
    if (has_flow) emit(&o, "    }\n");

    /* Output register map (see header comment): o0 = HPOS through the RSX
     * viewport transform, o1/o2 = colors, o5.x = fog, o7..o14 = TEX0..7. */
    emit(&o,
        "    VSOutput Out;\n"
        "    float4 _p = o[0];\n"
        "    Out.pos = float4(_p.xyz * vp_posscale.xyz + _p.w * vp_posoffset.xyz, _p.w);\n"
        "    Out.col0 = o[1]; Out.col1 = o[2]; Out.fog = o[5].xxxx;\n"
        "    Out.t0=o[7];  Out.t1=o[8];  Out.t2=o[9];  Out.t3=o[10];\n"
        "    Out.t4=o[11]; Out.t5=o[12]; Out.t6=o[13]; Out.t7=o[14];\n"
        "    return Out;\n"
        "}\n");

    (void)n_cond_skipped;
    (void)n_flow_skipped;
    if (o.overflow) return -1;
    return instrs;
}

/* ---- CPU evaluation of the position output (v258 ultrawide HUD placement) ----
 * rsx_vp_pos_slice_build() looks at a program once. For a branch-free program whose position path has no
 * condition-code test it finds the instructions that feed o[0] (HPOS) by a backward liveness pass (mode 1): only
 * those run per vertex. Anything else (flow control, CC tests on the position path, a long path) runs whole through
 * an interpreter with the program counter, call stack and condition codes (mode 2). rsx_vp_pos_slice_eval() runs one
 * vertex; both modes mirror the HLSL the decompiler emits statement by statement (vec unit, CC update, then the
 * scalar unit, then the branch; ARL + relative constant indexing; predicated writes). TXL reads return 0. */
static float vpe_mul1(float a, float b) { return (a == 0.0f || b == 0.0f) ? 0.0f : a * b; }
typedef struct { u32 d0, d1, d2, d3; } VpeIns;
static VpeIns vpe_rd(const u8* p) { VpeIns w = { rd_le(p), rd_le(p + 4), rd_le(p + 8), rd_le(p + 12) }; return w; }
#define VPE_SRC0(w) ((((w).d2 >> 23) & 0x1FF) | (((w).d1 & 0xFF) << 9))
#define VPE_SRC1(w) (((w).d2 >> 6) & 0x1FFFF)
#define VPE_SRC2(w) ((((w).d3 >> 21) & 0x7FF) | (((w).d2 & 0x3F) << 11))
/* which sources a vec op reads: bit0 = src0, bit1 = src1, bit2 = src2; -1 = not modelled */
static int vpe_vec_reads(u32 op)
{
    switch (op) {
    case 0x01: case 0x0D: case 0x0E: case 0x0F: case 0x16: return 1;
    case 0x02: case 0x05: case 0x06: case 0x07: case 0x08: case 0x09: case 0x0A: case 0x0B: case 0x0C:
    case 0x10: case 0x12: case 0x13: case 0x14: return 3;
    case 0x03: return 5;
    case 0x04: return 7;
    case 0x11: case 0x15: return 0;
    case 0x19: return 0;   /* TXL: modelled as zero */
    default: return -1;
    }
}
static int vpe_sca_ok(u32 op)
{
    return op == 0x01 || op == 0x02 || op == 0x03 || op == 0x04 || op == 0x05 || op == 0x06 || op == 0x07 ||
           op == 0x0D || op == 0x0E || op == 0x0F || op == 0x10;
}
int rsx_vp_pos_slice_build(const u8* ucode, u32 max_bytes, rsx_vp_pos_slice* sl)
{
    if (!sl) return 0;
    memset(sl, 0, sizeof *sl);
    if (!ucode) return 0;
    int n = 0, flow = 0;
    u32 all_in = 0; int all_rel = 0;
    {
        u32 off = 0; int ended = 0;
        while (off + 16 <= max_bytes && n < RSX_VP_MAX_INSTR) {
            const VpeIns w = vpe_rd(ucode + off);
            off += 16; n++;
            if (vp_is_flow((w.d1 >> 27) & 0x1F)) flow = 1;
            {   /* inputs any instruction may read (for the interpreter mode) */
                const u32 src[3] = { VPE_SRC0(w), VPE_SRC1(w), VPE_SRC2(w) };
                for (int k = 0; k < 3; k++) {
                    if ((src[k] & 3) == 2) all_in |= 1u << ((w.d1 >> 8) & 0xF);
                    if ((src[k] & 3) == 3 && ((w.d3 >> 1) & 1)) all_rel = 1;
                }
            }
            if (w.d3 & 1u) { ended = 1; break; }
        }
        if (!ended) { sl->why = 5; return 0; }
    }
    sl->n_instr = (u32)n;
    static u8 fl[RSX_VP_MAX_INSTR];
    u8 needR[32]; memset(needR, 0, sizeof needR);
    u8 needO = 0xF, needA[2] = { 0, 0 };
    int why = flow ? 1 : 0;
    memset(fl, 0, (size_t)n);
    for (int i = n - 1; i >= 0 && !why; i--) {
        const VpeIns w = vpe_rd(ucode + (size_t)i * 16);
        const u32 vec_op = (w.d1 >> 22) & 0x1F, sca_op = (w.d1 >> 27) & 0x1F;
        const u32 input_src = (w.d1 >> 8) & 0xF;
        const int index_const = (w.d3 >> 1) & 1, vec_result = (w.d0 >> 30) & 1;
        const int cond_test = ((w.d0 >> 13) & 1) && ((w.d0 >> 10) & 7) != 7;
        const u32 addr_sel = (w.d0 >> 24) & 1, addr_swz = w.d0 & 3;
        const u32 dst_tmp = (w.d0 >> 15) & 0x3F, dst_out = (w.d3 >> 2) & 0x1F, sca_dst_tmp = (w.d3 >> 7) & 0x3F;
        const int out0 = dst_out != 0x1F && (dst_out & 15) == 0;
        const u8 vm = (u8)((((w.d3 >> 16) & 1) << 0) | (((w.d3 >> 15) & 1) << 1) | (((w.d3 >> 14) & 1) << 2) | (((w.d3 >> 13) & 1) << 3));
        const u8 sm = (u8)((((w.d3 >> 20) & 1) << 0) | (((w.d3 >> 19) & 1) << 1) | (((w.d3 >> 18) & 1) << 2) | (((w.d3 >> 17) & 1) << 3));
        const u32 src[3] = { VPE_SRC0(w), VPE_SRC1(w), VPE_SRC2(w) };
        int reads = 0, live_s = 0, live_v = 0;
        /* scalar unit (runs after the vec unit, so it is visited first going backwards) */
        if (sm && sca_op) {
            const int wo = !vec_result && out0, wt = sca_dst_tmp != 0x3F;
            if ((wo && (sm & needO)) || (wt && (sm & needR[sca_dst_tmp & 31]))) {
                if (cond_test) { why = 2; break; }
                if (!vpe_sca_ok(sca_op)) { why = 3; break; }
                live_s = 1;
                if (wo) needO &= (u8)~sm;
                if (wt) needR[sca_dst_tmp & 31] &= (u8)~sm;
                reads |= 4;
            }
        }
        if (vm && vec_op) {
            if (vec_op == 0x0D) {   /* ARL */
                if (vm & needA[addr_sel]) { live_v = 1; needA[addr_sel] &= (u8)~vm; reads |= 1; }
            } else {
                const int wo = vec_result && out0, wt = dst_tmp != 0x3F;
                if ((wo && (vm & needO)) || (wt && (vm & needR[dst_tmp & 31]))) {
                    const int rd = vpe_vec_reads(vec_op);
                    if (cond_test) { why = 2; break; }
                    if (rd < 0) { why = 3; break; }
                    live_v = 1;
                    if (wo) needO &= (u8)~vm;
                    if (wt) needR[dst_tmp & 31] &= (u8)~vm;
                    reads |= rd;
                }
            }
        }
        if (!live_s && !live_v) continue;
        fl[i] = (u8)((live_v ? 1 : 0) | (live_s ? 2 : 0));
        for (int k = 0; k < 3; k++) {
            if (!(reads & (1 << k))) continue;
            const u32 sc = src[k];
            const u8 comps = (u8)((1u << ((sc >> 8) & 3)) | (1u << ((sc >> 10) & 3)) | (1u << ((sc >> 12) & 3)) | (1u << ((sc >> 14) & 3)));
            switch (sc & 3) {
            case 2: sl->in_mask |= 1u << (input_src & 15); break;
            case 3:
                if (index_const) { sl->crel = 1; needA[addr_sel] |= (u8)(1u << addr_swz); }
                break;
            default: needR[(sc >> 2) & 31] |= comps; break;
            }
        }
    }
    if (!why) {
        u32 m = 0;
        for (int i = 0; i < n; i++) if (fl[i]) m++;
        if (!m) why = 6;
        else if (m > RSX_VP_SLICE_MAX) why = 4;
        else {
            sl->n = 0;
            for (int i = 0; i < n; i++) if (fl[i]) { sl->ins[sl->n] = (u16)i; sl->fl[sl->n] = fl[i]; sl->n++; }
            sl->ok = 1;
            return 1;
        }
    }
    sl->why = why;
    if (why == 6) return 0;                    /* nothing writes the position */
    sl->ok = 2; sl->n = 0;                     /* whole program through the interpreter */
    sl->in_mask = all_in; sl->crel = (u32)all_rel;
    return 2;
}
typedef struct { float r[32][4]; float o0[4]; float cc[2][4]; int ar[2][4]; } VpeState;
static void vpe_src(u32 src, int is_abs, const float (*v)[4], u32 input_src, const float (*c)[4], u32 cidx,
                    const VpeState* S, float out[4])
{
    const float* base;
    switch (src & 3) {
    case 2:  base = v[input_src & 15]; break;
    case 3:  base = c[cidx & 511]; break;
    default: base = S->r[(src >> 2) & 31]; break;
    }
    const u32 sw[4] = { (src >> 14) & 3, (src >> 12) & 3, (src >> 10) & 3, (src >> 8) & 3 };
    const int neg = (src >> 16) & 1;
    for (int i = 0; i < 4; i++) {
        float x = base[sw[i]];
        if (is_abs) x = fabsf(x);
        out[i] = neg ? -x : x;
    }
}
static int vpe_cmp(float x, u32 cond)
{
    switch (cond) {
    case 1: return x < 0.0f;  case 2: return x == 0.0f; case 3: return x <= 0.0f;
    case 4: return x > 0.0f;  case 5: return x != 0.0f; case 6: return x >= 0.0f;
    default: return 0;
    }
}
/* dst.mask = R.mask, predicated per component by the instruction's condition-code test (emit_store_cc) */
static void vpe_store(float* dst, const float* R, const int* mask, const VpeIns* w, const VpeState* S)
{
    const u32 cond = (w->d0 >> 10) & 7;
    if (!(((w->d0 >> 13) & 1) && cond != 7)) { for (int i = 0; i < 4; i++) if (mask[i]) dst[i] = R[i]; return; }
    if (cond == 0) return;
    const float* cc = S->cc[(w->d0 >> 25) & 1];
    const u32 sw[4] = { (w->d0 >> 8) & 3, (w->d0 >> 6) & 3, (w->d0 >> 4) & 3, (w->d0 >> 2) & 3 };
    for (int i = 0; i < 4; i++) if (mask[i] && vpe_cmp(cc[sw[i]], cond)) dst[i] = R[i];
}
/* one instruction's ALU work; do_vec / do_sca select the units */
static void vpe_exec(const VpeIns* wp, int do_vec, int do_sca, const float (*c)[4], const float (*v)[4], VpeState* S)
{
    const VpeIns w = *wp;
    const u32 vec_op = (w.d1 >> 22) & 0x1F, sca_op = (w.d1 >> 27) & 0x1F;
    const u32 input_src = (w.d1 >> 8) & 0xF;
    const u32 cbase = (w.d1 >> 12) & 0x3FF;
    const int rel = (w.d3 >> 1) & 1;
    const int sat = (w.d0 >> 26) & 1, vec_result = (w.d0 >> 30) & 1;
    const u32 dst_tmp = (w.d0 >> 15) & 0x3F, dst_out = (w.d3 >> 2) & 0x1F, sca_dst_tmp = (w.d3 >> 7) & 0x3F;
    const int out0 = dst_out != 0x1F && (dst_out & 15) == 0;
    const int vm[4] = { (w.d3 >> 16) & 1, (w.d3 >> 15) & 1, (w.d3 >> 14) & 1, (w.d3 >> 13) & 1 };
    const int sm[4] = { (w.d3 >> 20) & 1, (w.d3 >> 19) & 1, (w.d3 >> 18) & 1, (w.d3 >> 17) & 1 };
    float A[4] = { 0, 0, 0, 0 }, B[4] = { 0, 0, 0, 0 }, C[4] = { 0, 0, 0, 0 }, R[4];
    int i;
    if (do_vec && (vm[0] | vm[1] | vm[2] | vm[3]) && vec_op) {
        const int rd = vpe_vec_reads(vec_op);
        const u32 cidx = rel ? (u32)((int)cbase + S->ar[(w.d0 >> 24) & 1][w.d0 & 3]) : cbase;
        if (rd >= 0) {
            if (rd & 1) vpe_src(VPE_SRC0(w), (w.d0 >> 21) & 1, v, input_src, c, cidx, S, A);
            if (rd & 2) vpe_src(VPE_SRC1(w), (w.d0 >> 22) & 1, v, input_src, c, cidx, S, B);
            if (rd & 4) vpe_src(VPE_SRC2(w), (w.d0 >> 23) & 1, v, input_src, c, cidx, S, C);
            switch (vec_op) {
            case 0x01: memcpy(R, A, sizeof R); break;
            case 0x02: for (i = 0; i < 4; i++) R[i] = vpe_mul1(A[i], B[i]); break;
            case 0x03: for (i = 0; i < 4; i++) R[i] = A[i] + C[i]; break;
            case 0x04: for (i = 0; i < 4; i++) R[i] = vpe_mul1(A[i], B[i]) + C[i]; break;
            case 0x05: R[0] = vpe_mul1(A[0], B[0]) + vpe_mul1(A[1], B[1]) + vpe_mul1(A[2], B[2]); R[1] = R[2] = R[3] = R[0]; break;
            case 0x06: R[0] = vpe_mul1(A[0], B[0]) + vpe_mul1(A[1], B[1]) + vpe_mul1(A[2], B[2]) + B[3]; R[1] = R[2] = R[3] = R[0]; break;
            case 0x07: R[0] = vpe_mul1(A[0], B[0]) + vpe_mul1(A[1], B[1]) + vpe_mul1(A[2], B[2]) + vpe_mul1(A[3], B[3]); R[1] = R[2] = R[3] = R[0]; break;
            case 0x08: R[0] = 1.0f; R[1] = A[1] * B[1]; R[2] = A[2]; R[3] = B[3]; break;
            case 0x09: for (i = 0; i < 4; i++) R[i] = A[i] < B[i] ? A[i] : B[i]; break;
            case 0x0A: for (i = 0; i < 4; i++) R[i] = A[i] > B[i] ? A[i] : B[i]; break;
            case 0x0B: for (i = 0; i < 4; i++) R[i] = (float)(A[i] < B[i]); break;
            case 0x0C: for (i = 0; i < 4; i++) R[i] = (float)(A[i] >= B[i]); break;
            case 0x0E: for (i = 0; i < 4; i++) R[i] = A[i] - floorf(A[i]); break;
            case 0x0F: for (i = 0; i < 4; i++) R[i] = floorf(A[i]); break;
            case 0x10: for (i = 0; i < 4; i++) R[i] = (float)(A[i] == B[i]); break;
            case 0x12: for (i = 0; i < 4; i++) R[i] = (float)(A[i] > B[i]); break;
            case 0x13: for (i = 0; i < 4; i++) R[i] = (float)(A[i] <= B[i]); break;
            case 0x14: for (i = 0; i < 4; i++) R[i] = (float)(A[i] != B[i]); break;
            case 0x15: for (i = 0; i < 4; i++) R[i] = 1.0f; break;
            case 0x16: for (i = 0; i < 4; i++) R[i] = (float)((A[i] > 0) - (A[i] < 0)); break;
            default:   for (i = 0; i < 4; i++) R[i] = 0.0f; break;   /* SFL, TXL */
            }
            if (vec_op == 0x0D) {   /* ARL: not predicated, no CC update */
                for (i = 0; i < 4; i++) if (vm[i]) S->ar[(w.d0 >> 24) & 1][i] = (int)floorf(A[i]);
            } else {
                if (sat) for (i = 0; i < 4; i++) R[i] = R[i] < 0 ? 0 : R[i] > 1 ? 1 : R[i];
                if (vec_result && out0) vpe_store(S->o0, R, vm, &w, S);
                if (dst_tmp != 0x3F) vpe_store(S->r[dst_tmp & 31], R, vm, &w, S);
                if (((w.d0 >> 14) & 1) && ((w.d0 >> 29) & 1)) vpe_store(S->cc[(w.d0 >> 25) & 1], R, vm, &w, S);
            }
        }
    }
    if (do_sca && (sm[0] | sm[1] | sm[2] | sm[3]) && vpe_sca_ok(sca_op)) {
        const u32 cidx = rel ? (u32)((int)cbase + S->ar[(w.d0 >> 24) & 1][w.d0 & 3]) : cbase;
        float s = 0.0f; int vec = 0;
        vpe_src(VPE_SRC2(w), (w.d0 >> 23) & 1, v, input_src, c, cidx, S, C);
        switch (sca_op) {
        case 0x01: memcpy(R, C, sizeof R); vec = 1; break;
        case 0x02: s = 1.0f / C[0]; break;
        case 0x03: s = 1.0f / C[0]; if (s < 5.42101e-20f) s = 5.42101e-20f; if (s > 1.884467e19f) s = 1.884467e19f; break;
        case 0x04: s = 1.0f / sqrtf(fmaxf(fabsf(C[0]), 1e-10f)); break;
        case 0x05: case 0x0E: s = exp2f(C[0]); break;
        case 0x06: case 0x0D: s = log2f(fmaxf(fabsf(C[0]), 1e-10f)); break;
        case 0x0F: s = sinf(C[0]); break;
        case 0x10: s = cosf(C[0]); break;
        default:   R[0] = 1.0f; R[1] = fmaxf(C[0], 0.0f);   /* 0x07 LIT */
                   R[2] = C[0] > 0.0f ? exp2f(fminf(fmaxf(C[3], -127.996f), 127.996f) * log2f(fmaxf(C[1], 1e-10f))) : 0.0f;
                   R[3] = 1.0f; vec = 1; break;
        }
        if (!vec) R[0] = R[1] = R[2] = R[3] = s;
        if (sat) for (i = 0; i < 4; i++) R[i] = R[i] < 0 ? 0 : R[i] > 1 ? 1 : R[i];
        if (!vec_result && out0) vpe_store(S->o0, R, sm, &w, S);
        if (sca_dst_tmp != 0x3F) vpe_store(S->r[sca_dst_tmp & 31], R, sm, &w, S);
    }
}
int rsx_vp_pos_slice_eval(const u8* ucode, const rsx_vp_pos_slice* sl, const float (*c)[4], const float (*v)[4], float hpos[4])
{
    if (!ucode || !sl || !sl->ok || !c || !v || !hpos) return -1;
    VpeState S;
    memset(&S, 0, sizeof S);
    S.o0[3] = 1.0f;
    if (sl->ok == 1) {
        for (u32 q = 0; q < sl->n; q++) {
            const VpeIns w = vpe_rd(ucode + (size_t)sl->ins[q] * 16);
            vpe_exec(&w, sl->fl[q] & 1, sl->fl[q] & 2, c, v, &S);
        }
    } else {
        /* the decompiler's block state machine, run directly: sequential, with BRA/BRI/CAL/CLI/RET */
        const int n = (int)sl->n_instr;
        int pc = 0, cs[8], csp = 0, steps = 0;
        while (pc >= 0 && pc < n) {
            if (++steps > 4096) return -1;
            const VpeIns w = vpe_rd(ucode + (size_t)pc * 16);
            const u32 sca_op = (w.d1 >> 27) & 0x1F;
            const int next = pc + 1;
            vpe_exec(&w, 1, 1, c, v, &S);
            if (!vp_is_flow(sca_op)) { pc = next; continue; }
            const u32 cond = (w.d0 >> 10) & 7;
            const int take = cond == 7 ? 1 : cond == 0 ? 0 : vpe_cmp(S.cc[(w.d0 >> 25) & 1][(w.d0 >> 8) & 3], cond);
            const int tgt = (int)vp_branch_target(w.d0, w.d2, w.d3);
            if (sca_op == 0x09 || sca_op == 0x08) pc = take ? tgt : next;                                  /* BRI, BRA */
            else if (sca_op == 0x0A || sca_op == 0x0B) {                                                   /* CAL, CLI */
                if (take) { cs[csp] = next; csp = csp + 1 < 7 ? csp + 1 : 7; pc = tgt; } else pc = next;
            } else if (sca_op == 0x0C) {                                                                   /* RET */
                if (take) { if (csp > 0) { csp--; pc = cs[csp]; } else pc = -1; } else pc = next;
            } else pc = next;                                                                              /* BRB / CLB: not modelled */
        }
    }
    memcpy(hpos, S.o0, sizeof S.o0);
    return 0;
}
