/* spu_jobcap.c -- see spu_jobcap.h. Plain C99 + libc. */
#include "spu_jobcap.h"

#define PS3CAP_IMPLEMENTATION
#include "../capture/ps3cap.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* ---------------------------------------------------------------- sparse guest memory -- */
#define PG_SHIFT 12u
#define PG_SIZE  (1u << PG_SHIFT)
#define PG_BITS  (PG_SIZE / 8u)

typedef struct jc_page {
    uint64_t pn;
    uint8_t  data[PG_SIZE];
    uint8_t  valid[PG_BITS];     /* byte holds a known value */
    uint8_t  written[PG_BITS];   /* the job wrote this byte */
    uint8_t  shadow[PG_BITS];    /* replay load: written before first read (initial value irrelevant) */
} jc_page;

typedef struct jc_mem {
    jc_page** slot;              /* open addressing, power-of-two size */
    uint32_t  cap, n;
} jc_mem;

static uint32_t jc_hash(uint64_t pn) { return (uint32_t)((pn * 0x9E3779B97F4A7C15ull) >> 32); }

static jc_page* jc_page_get(jc_mem* m, uint64_t pn, int create)
{
    if (m->cap) {
        for (uint32_t i = jc_hash(pn) & (m->cap - 1);; i = (i + 1) & (m->cap - 1)) {
            jc_page* p = m->slot[i];
            if (!p) break;
            if (p->pn == pn) return p;
        }
    }
    if (!create) return NULL;
    if ((m->n + 1) * 2 > m->cap) {   /* grow */
        uint32_t nc = m->cap ? m->cap * 2 : 64;
        jc_page** ns = (jc_page**)calloc(nc, sizeof *ns);
        if (!ns) return NULL;
        for (uint32_t k = 0; k < m->cap; k++) {
            jc_page* p = m->slot[k];
            if (!p) continue;
            uint32_t i = jc_hash(p->pn) & (nc - 1);
            while (ns[i]) i = (i + 1) & (nc - 1);
            ns[i] = p;
        }
        free(m->slot);
        m->slot = ns;
        m->cap = nc;
    }
    jc_page* p = (jc_page*)calloc(1, sizeof *p);
    if (!p) return NULL;
    p->pn = pn;
    uint32_t i = jc_hash(pn) & (m->cap - 1);
    while (m->slot[i]) i = (i + 1) & (m->cap - 1);
    m->slot[i] = p;
    m->n++;
    return p;
}

static void jc_mem_free(jc_mem* m)
{
    for (uint32_t i = 0; i < m->cap; i++) free(m->slot[i]);
    free(m->slot);
    memset(m, 0, sizeof *m);
}

#define BIT_GET(a, i) (((a)[(i) >> 3] >> ((i) & 7)) & 1)
#define BIT_SET(a, i) ((a)[(i) >> 3] |= (uint8_t)(1u << ((i) & 7)))

static int jc_cmp_page(const void* a, const void* b)
{
    const jc_page* x = *(const jc_page* const*)a;
    const jc_page* y = *(const jc_page* const*)b;
    return x->pn < y->pn ? -1 : x->pn > y->pn;
}

/* pages sorted by address (caller frees the array, not the pages) */
static jc_page** jc_sorted(const jc_mem* m)
{
    jc_page** v = (jc_page**)malloc((m->n ? m->n : 1) * sizeof *v);
    if (!v) return NULL;
    uint32_t k = 0;
    for (uint32_t i = 0; i < m->cap; i++) if (m->slot[i]) v[k++] = m->slot[i];
    qsort(v, k, sizeof *v, jc_cmp_page);
    return v;
}

/* ------------------------------------------------------------------------ byte buffer -- */
typedef struct jc_buf { uint8_t* p; size_t n, cap; int oom; } jc_buf;

static void jc_put(jc_buf* b, const void* d, size_t n)
{
    if (b->oom) return;
    if (b->n + n > b->cap) {
        size_t nc = b->cap ? b->cap : 4096;
        while (nc < b->n + n) nc *= 2;
        uint8_t* np = (uint8_t*)realloc(b->p, nc);
        if (!np) { b->oom = 1; return; }
        b->p = np;
        b->cap = nc;
    }
    if (n) memcpy(b->p + b->n, d, n);
    b->n += n;
}

static void jc_put_event(jc_buf* b, int kind, int flags, uint32_t ch, uint64_t ea, uint32_t value, const void* data, uint32_t size)
{
    ps3cap_ev_hdr h;
    uint8_t raw[24];
    static const uint8_t z[8] = { 0 };
    h.kind = (uint8_t)kind; h.flags = (uint8_t)flags; h.ch = (uint16_t)ch; h.size = size;
    h.ea = ea; h.value = value; h.reserved = 0;
    ps3cap_ev_pack(raw, &h);
    jc_put(b, raw, 24);
    jc_put(b, data, size);
    jc_put(b, z, (size_t)(ps3cap_pad8(size) - size));
}

/* ----------------------------------------------------------------------- channel queues -- */
typedef struct jc_q { uint32_t* v; uint32_t n, cap, rd; } jc_q;

static void jc_q_push(jc_q* q, uint32_t v)
{
    if (q->n == q->cap) {
        uint32_t nc = q->cap ? q->cap * 2 : 16;
        uint32_t* nv = (uint32_t*)realloc(q->v, nc * sizeof *nv);
        if (!nv) return;
        q->v = nv;
        q->cap = nc;
    }
    q->v[q->n++] = v;
}

/* recorded atomic ops, in order */
typedef struct jc_atom { uint8_t kind, applied; uint32_t stat; } jc_atom;
/* recorded reads, in order (data points into the loaded file) */
typedef struct jc_read { uint8_t kind; uint32_t size; uint64_t ea; const uint8_t* data; } jc_read;

/* ---------------------------------------------------------------------------- the job -- */
struct spu_jobcap {
    int             replay;
    spu_jobcap_meta meta;
    uint8_t         in_gpr[SPU_JOBCAP_GPR_BYTES];
    uint8_t*        in_ls;
    jc_mem          mem;
    jc_buf          ev;              /* record: the full log; replay: the replay's own events */
    uint64_t        nev;
    uint64_t        external;        /* record: bytes another thread changed under the job */
    uint64_t        diverge;         /* replay: anything the capture cannot answer */
    uint64_t        div_read_bytes, div_ch, div_atom;
    jc_q            chq[2][128];     /* replay: [0] CH_READ, [1] CH_COUNT values per channel */
    jc_atom*        atoms;
    uint32_t        natoms, atom_rd;
    jc_read*        reads;
    uint32_t        nreads, read_rd;
    uint64_t        desync;          /* replay: reads served from the memory image, not the recorded stream */
    ps3cap_file     file;            /* replay: the loaded capture (keeps meta JSON alive) */
};

const spu_jobcap_meta* spu_jobcap_meta_of(const spu_jobcap* j) { return &j->meta; }
const void*    spu_jobcap_in_gpr(const spu_jobcap* j) { return j->in_gpr; }
const uint8_t* spu_jobcap_in_ls(const spu_jobcap* j) { return j->in_ls; }
uint64_t spu_jobcap_divergences(const spu_jobcap* j) { return j->diverge; }
uint64_t spu_jobcap_events(const spu_jobcap* j) { return j->nev; }

static spu_jobcap* jc_new(void)
{
    spu_jobcap* j = (spu_jobcap*)calloc(1, sizeof *j);
    if (!j) return NULL;
    j->in_ls = (uint8_t*)malloc(SPU_JOBCAP_LS_BYTES);
    if (!j->in_ls) { free(j); return NULL; }
    return j;
}

void spu_jobcap_free(spu_jobcap* j)
{
    if (!j) return;
    jc_mem_free(&j->mem);
    free(j->ev.p);
    for (int k = 0; k < 2; k++) for (int c = 0; c < 128; c++) free(j->chq[k][c].v);
    free(j->atoms);
    free(j->reads);
    free(j->in_ls);
    ps3cap_free(&j->file);
    free(j);
}

/* ------------------------------------------------------------------------------ record -- */
spu_jobcap* spu_jobcap_rec_begin(const void* gpr, const uint8_t* ls, const spu_jobcap_meta* m)
{
    spu_jobcap* j = jc_new();
    if (!j) return NULL;
    memcpy(j->in_gpr, gpr, SPU_JOBCAP_GPR_BYTES);
    memcpy(j->in_ls, ls, SPU_JOBCAP_LS_BYTES);
    j->meta = *m;
    return j;
}

void spu_jobcap_rec_read(spu_jobcap* j, int kind, uint32_t cmd, uint64_t ea, const void* data, uint32_t size, uint32_t stat)
{
    const uint8_t* s = (const uint8_t*)data;
    for (uint32_t i = 0; i < size; i++) {
        const uint64_t a = ea + i;
        jc_page* p = jc_page_get(&j->mem, a >> PG_SHIFT, 1);
        if (!p) continue;
        const uint32_t o = (uint32_t)(a & (PG_SIZE - 1));
        if (BIT_GET(p->valid, o) && p->data[o] != s[i]) j->external++;
        p->data[o] = s[i];
        BIT_SET(p->valid, o);
    }
    jc_put_event(&j->ev, kind, 0, cmd, ea, stat, data, size);
    j->nev++;
}

void spu_jobcap_rec_write(spu_jobcap* j, int kind, uint32_t cmd, uint64_t ea, const void* data, uint32_t size, uint32_t stat, int applied)
{
    if (applied || kind == PS3CAP_EV_WRITE) {
        const uint8_t* s = (const uint8_t*)data;
        for (uint32_t i = 0; i < size; i++) {
            const uint64_t a = ea + i;
            jc_page* p = jc_page_get(&j->mem, a >> PG_SHIFT, 1);
            if (!p) continue;
            const uint32_t o = (uint32_t)(a & (PG_SIZE - 1));
            p->data[o] = s[i];
            BIT_SET(p->valid, o);
            BIT_SET(p->written, o);
        }
    }
    jc_put_event(&j->ev, kind, applied ? 1 : 0, cmd, ea, stat, data, size);
    j->nev++;
}

void spu_jobcap_rec_channel(spu_jobcap* j, int kind, uint32_t ch, uint32_t value)
{
    jc_put_event(&j->ev, kind, 0, ch, 0, value, NULL, 0);
    j->nev++;
}

/* ------------------------------------------------------------------------ file output -- */
static void jc_meta_json(char* out, size_t cap, const char* kind, const spu_jobcap* j, const char* extra)
{
    const spu_jobcap_meta* m = &j->meta;
    snprintf(out, cap,
             "{\"kind\": \"%s\", \"format\": 1, \"reg_layout\": \"ps3recomp-u128\", "
             "\"entry_pc\": %u, \"return_pc\": %u, \"host_depth\": %u, \"image_id\": %d, \"resident_ovl\": %d, "
             "\"policy_mode\": %d, \"int_enable\": %u, \"event_mask\": %u, \"event_status\": %u, \"srr0\": %u, "
             "\"atomic_stat\": %u, \"mfc_tag_mask\": %u, \"spu_id\": %u, \"spu_group_id\": %u, "
             "\"events\": %llu, \"external_changes\": %llu, \"divergences\": %llu, "
             "\"divergent_read_bytes\": %llu, \"divergent_channel_reads\": %llu, \"divergent_atomics\": %llu, "
             "\"read_desyncs\": %llu%s%s}",
             kind, m->entry_pc, m->return_pc, m->host_depth, m->image_id, m->resident_ovl, m->policy_mode,
             m->int_enable, m->event_mask, m->event_status, m->srr0, m->atomic_stat, m->mfc_tag_mask,
             m->spu_id, m->spu_group_id, (unsigned long long)j->nev, (unsigned long long)j->external,
             (unsigned long long)j->diverge, (unsigned long long)j->div_read_bytes,
             (unsigned long long)j->div_ch, (unsigned long long)j->div_atom, (unsigned long long)j->desync,
             (extra && *extra) ? ", " : "", (extra && *extra) ? extra : "");
}

/* every byte the job wrote, final value, as MEMS records (runs merged) */
static void jc_write_mems(ps3cap_writer* w, const jc_mem* m, uint32_t flags)
{
    jc_buf b = { 0 };
    static const uint8_t z[8] = { 0 };
    jc_page** pages = jc_sorted(m);
    if (!pages) { w->err = 1; return; }
    uint64_t run_ea = 0; uint32_t run_len = 0; size_t run_hdr = 0;
    for (uint32_t k = 0; k < m->n; k++) {
        const jc_page* p = pages[k];
        for (uint32_t o = 0; o < PG_SIZE; o++) {
            if (!BIT_GET(p->written, o)) continue;
            const uint64_t a = (p->pn << PG_SHIFT) + o;
            if (run_len && a == run_ea + run_len) {
                jc_put(&b, &p->data[o], 1);
                run_len++;
                continue;
            }
            if (run_len) {   /* close the previous run */
                ps3cap_le32(b.p + run_hdr + 8, run_len);
                jc_put(&b, z, (size_t)(ps3cap_pad8(run_len) - run_len));
            }
            uint8_t h[16];
            ps3cap_le64(h, a); ps3cap_le32(h + 8, 0); ps3cap_le32(h + 12, 0);
            run_hdr = b.n;
            jc_put(&b, h, 16);
            jc_put(&b, &p->data[o], 1);
            run_ea = a; run_len = 1;
        }
    }
    if (run_len) {
        ps3cap_le32(b.p + run_hdr + 8, run_len);
        jc_put(&b, z, (size_t)(ps3cap_pad8(run_len) - run_len));
    }
    free(pages);
    if (b.oom) w->err = 1;
    ps3cap_chunk(w, "MEMS", flags, b.p, b.n);
    free(b.p);
}

int spu_jobcap_rec_end(spu_jobcap* j, const void* gpr, const uint8_t* ls, const char* path, const char* extra_json)
{
    ps3cap_writer w;
    char meta[2048];
    int rc = -1;
    if (j->ev.oom) { spu_jobcap_free(j); return -1; }
    jc_meta_json(meta, sizeof meta, "spu_job", j, extra_json);
    if (ps3cap_open(&w, path) == 0) {
        ps3cap_chunk(&w, "META", PS3CAP_PHASE_IN, meta, strlen(meta));
        ps3cap_chunk(&w, "SPUR", PS3CAP_PHASE_IN, j->in_gpr, SPU_JOBCAP_GPR_BYTES);
        ps3cap_chunk(&w, "LS  ", PS3CAP_PHASE_IN, j->in_ls, SPU_JOBCAP_LS_BYTES);
        ps3cap_chunk(&w, "EVTS", PS3CAP_PHASE_IN, j->ev.p, j->ev.n);
        ps3cap_chunk(&w, "SPUR", PS3CAP_PHASE_OUT, gpr, SPU_JOBCAP_GPR_BYTES);
        ps3cap_chunk(&w, "LS  ", PS3CAP_PHASE_OUT, ls, SPU_JOBCAP_LS_BYTES);
        jc_write_mems(&w, &j->mem, PS3CAP_PHASE_OUT);
        rc = ps3cap_close(&w);
    }
    spu_jobcap_free(j);
    return rc;
}

/* ------------------------------------------------------------------------------ replay -- */
static int json_u32(const char* js, size_t n, const char* key, uint32_t* out)
{
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\":", key);
    const size_t pl = strlen(pat);
    for (size_t i = 0; i + pl <= n; i++) {
        if (memcmp(js + i, pat, pl) != 0) continue;
        const char* p = js + i + pl;
        while (p < js + n && (*p == ' ' || *p == '\t')) p++;
        char tmp[32]; size_t k = 0;
        while (p < js + n && k + 1 < sizeof tmp && (*p == '-' || (*p >= '0' && *p <= '9'))) tmp[k++] = *p++;
        tmp[k] = 0;
        if (!k) return 0;
        *out = (uint32_t)strtoll(tmp, NULL, 10);
        return 1;
    }
    return 0;
}

spu_jobcap* spu_jobcap_replay_load(const char* path, char* err, size_t errlen)
{
    spu_jobcap* j = jc_new();
    if (!j) { if (err) snprintf(err, errlen, "out of memory"); return NULL; }
    j->replay = 1;
    if (ps3cap_load(&j->file, path, err, errlen) != 0) { spu_jobcap_free(j); return NULL; }
    ps3cap_chunk_view meta, gpr, ls, ev;
    if (!ps3cap_find(&j->file, "META", -1, &meta) || !ps3cap_find(&j->file, "SPUR", PS3CAP_PHASE_IN, &gpr) ||
        !ps3cap_find(&j->file, "LS  ", PS3CAP_PHASE_IN, &ls) || !ps3cap_find(&j->file, "EVTS", PS3CAP_PHASE_IN, &ev)) {
        if (err) snprintf(err, errlen, "%s: not an SPU job capture (needs META and input SPUR, LS, EVTS)", path);
        spu_jobcap_free(j);
        return NULL;
    }
    if (gpr.size != SPU_JOBCAP_GPR_BYTES || ls.size != SPU_JOBCAP_LS_BYTES) {
        if (err) snprintf(err, errlen, "%s: register or local-store chunk has the wrong size", path);
        spu_jobcap_free(j);
        return NULL;
    }
    memcpy(j->in_gpr, gpr.data, SPU_JOBCAP_GPR_BYTES);
    memcpy(j->in_ls, ls.data, SPU_JOBCAP_LS_BYTES);
    {
        const char* js = (const char*)meta.data; const size_t n = (size_t)meta.size;
        spu_jobcap_meta* m = &j->meta; uint32_t v;
#define MU(k) if (json_u32(js, n, #k, &v)) m->k = v
#define MI(k) if (json_u32(js, n, #k, &v)) m->k = (int32_t)v
        MU(entry_pc); MU(return_pc); MU(host_depth); MI(image_id); MI(resident_ovl); MI(policy_mode);
        MU(int_enable); MU(event_mask); MU(event_status); MU(srr0); MU(atomic_stat); MU(mfc_tag_mask);
        MU(spu_id); MU(spu_group_id);
#undef MU
#undef MI
    }
    /* initial memory = the first value the job saw for each byte it read before writing it */
    size_t pos = 0;
    while (pos + 24 <= ev.size) {
        ps3cap_ev_hdr h;
        ps3cap_ev_unpack(&h, ev.data + pos);
        const uint8_t* d = ev.data + pos + 24;
        if (pos + 24 + h.size > ev.size) break;
        switch (h.kind) {
        case PS3CAP_EV_READ:
        case PS3CAP_EV_ATOM_READ:
            for (uint32_t i = 0; i < h.size; i++) {
                const uint64_t a = h.ea + i;
                jc_page* p = jc_page_get(&j->mem, a >> PG_SHIFT, 1);
                if (!p) continue;
                const uint32_t o = (uint32_t)(a & (PG_SIZE - 1));
                if (!BIT_GET(p->valid, o) && !BIT_GET(p->shadow, o)) { p->data[o] = d[i]; BIT_SET(p->valid, o); }
            }
            break;
        case PS3CAP_EV_WRITE:
        case PS3CAP_EV_ATOM_WRITE:
            if (h.kind == PS3CAP_EV_WRITE || (h.flags & 1))
                for (uint32_t i = 0; i < h.size; i++) {
                    const uint64_t a = h.ea + i;
                    jc_page* p = jc_page_get(&j->mem, a >> PG_SHIFT, 1);
                    if (p) BIT_SET(p->shadow, (uint32_t)(a & (PG_SIZE - 1)));
                }
            break;
        case PS3CAP_EV_CH_READ:  jc_q_push(&j->chq[0][h.ch & 127], h.value); break;
        case PS3CAP_EV_CH_COUNT: jc_q_push(&j->chq[1][h.ch & 127], h.value); break;
        default: break;
        }
        if (h.kind == PS3CAP_EV_READ || h.kind == PS3CAP_EV_ATOM_READ) {
            jc_read* nr = (jc_read*)realloc(j->reads, (j->nreads + 1) * sizeof *nr);
            if (nr) { j->reads = nr; nr[j->nreads].kind = h.kind; nr[j->nreads].size = h.size; nr[j->nreads].ea = h.ea; nr[j->nreads].data = d; j->nreads++; }
        }
        if (h.kind == PS3CAP_EV_ATOM_READ || h.kind == PS3CAP_EV_ATOM_WRITE) {
            jc_atom* na = (jc_atom*)realloc(j->atoms, (j->natoms + 1) * sizeof *na);
            if (na) { j->atoms = na; na[j->natoms].kind = h.kind; na[j->natoms].applied = h.flags & 1; na[j->natoms].stat = h.value; j->natoms++; }
        }
        pos += 24 + (size_t)ps3cap_pad8(h.size);
    }
    return j;
}

uint32_t spu_jobcap_replay_read(spu_jobcap* j, int kind, uint64_t ea, void* dst, uint32_t size, uint32_t* stat)
{
    uint8_t* d = (uint8_t*)dst;
    uint32_t missing = 0;
    /* In step with the recording (same kind, address and size as the next recorded read): return what the
     * live job got, which includes changes other threads made while it ran. Otherwise fall back to the
     * memory image (first values seen + the replay's own writes) and count a desync. */
    const jc_read* r = j->read_rd < j->nreads ? &j->reads[j->read_rd] : NULL;
    if (r && r->kind == (uint8_t)kind && r->ea == ea && r->size == size) {
        memcpy(d, r->data, size);
        j->read_rd++;
        for (uint32_t i = 0; i < size; i++) {
            const uint64_t a = ea + i;
            jc_page* p = jc_page_get(&j->mem, a >> PG_SHIFT, 1);
            if (!p) continue;
            const uint32_t o = (uint32_t)(a & (PG_SIZE - 1));
            if (!BIT_GET(p->written, o)) { p->data[o] = d[i]; BIT_SET(p->valid, o); }
            else if (p->data[o] != d[i]) d[i] = p->data[o];   /* the replay's own store wins over the recording */
        }
    } else {
        j->desync++;
        for (uint32_t i = 0; i < size; i++) {
            const uint64_t a = ea + i;
            jc_page* p = jc_page_get(&j->mem, a >> PG_SHIFT, 0);
            const uint32_t o = (uint32_t)(a & (PG_SIZE - 1));
            if (p && BIT_GET(p->valid, o)) d[i] = p->data[o];
            else { d[i] = 0; missing++; }
        }
    }
    if (missing) { j->diverge++; j->div_read_bytes += missing; }
    if (kind == PS3CAP_EV_ATOM_READ) {
        uint32_t s = 4;   /* MFC_GETLLAR_SUCCESS */
        if (j->atom_rd < j->natoms && j->atoms[j->atom_rd].kind == PS3CAP_EV_ATOM_READ) s = j->atoms[j->atom_rd++].stat;
        else { j->diverge++; j->div_atom++; }
        if (stat) *stat = s;
    }
    jc_put_event(&j->ev, kind, 0, 0, ea, stat ? *stat : 0, dst, size);
    j->nev++;
    return missing;
}

void spu_jobcap_replay_write(spu_jobcap* j, int kind, uint32_t cmd, uint64_t ea, const void* src, uint32_t size,
                             uint32_t* stat, int* applied)
{
    int ap = 1; uint32_t s = 0;
    if (kind == PS3CAP_EV_ATOM_WRITE) {
        if (j->atom_rd < j->natoms && j->atoms[j->atom_rd].kind == PS3CAP_EV_ATOM_WRITE) {
            ap = j->atoms[j->atom_rd].applied; s = j->atoms[j->atom_rd].stat; j->atom_rd++;
        } else { j->diverge++; j->div_atom++; }   /* store it anyway: the comparison will show it */
    }
    if (ap) {
        const uint8_t* b = (const uint8_t*)src;
        for (uint32_t i = 0; i < size; i++) {
            const uint64_t a = ea + i;
            jc_page* p = jc_page_get(&j->mem, a >> PG_SHIFT, 1);
            if (!p) continue;
            const uint32_t o = (uint32_t)(a & (PG_SIZE - 1));
            p->data[o] = b[i];
            BIT_SET(p->valid, o);
            BIT_SET(p->written, o);
        }
    }
    if (stat) *stat = s;
    if (applied) *applied = ap;
    jc_put_event(&j->ev, kind, ap, cmd, ea, s, src, size);
    j->nev++;
}

int spu_jobcap_replay_chread(spu_jobcap* j, int kind, uint32_t ch, uint32_t* value)
{
    jc_q* q = &j->chq[kind == PS3CAP_EV_CH_COUNT ? 1 : 0][ch & 127];
    int rc = 0;
    if (q->rd < q->n) *value = q->v[q->rd++];
    else {
        /* a count past the end repeats the last one (polling loops re-read it); a read cannot be invented */
        *value = (kind == PS3CAP_EV_CH_COUNT && q->n) ? q->v[q->n - 1] : 0;
        if (kind != PS3CAP_EV_CH_COUNT || !q->n) { j->diverge++; j->div_ch++; rc = -1; }
    }
    jc_put_event(&j->ev, kind, 0, ch, 0, *value, NULL, 0);
    j->nev++;
    return rc;
}

void spu_jobcap_replay_chwrite(spu_jobcap* j, uint32_t ch, uint32_t value)
{
    jc_put_event(&j->ev, PS3CAP_EV_CH_WRITE, 0, ch, 0, value, NULL, 0);
    j->nev++;
}

int spu_jobcap_replay_finish(spu_jobcap* j, const void* gpr, const uint8_t* ls, const char* path, const char* extra_json)
{
    ps3cap_writer w;
    char meta[2048];
    int rc = -1;
    /* recorded reads/atomics/channel values the replay never used are a divergence too */
    for (int k = 0; k < 2; k++) for (int c = 0; c < 128; c++) {
        const jc_q* q = &j->chq[k][c];
        if (k == 0 && q->rd < q->n) { j->diverge++; j->div_ch += q->n - q->rd; }
    }
    if (j->atom_rd < j->natoms) { j->diverge++; j->div_atom += j->natoms - j->atom_rd; }
    jc_meta_json(meta, sizeof meta, "spu_job_result", j, extra_json);
    if (ps3cap_open(&w, path) == 0) {
        ps3cap_chunk(&w, "META", PS3CAP_PHASE_OUT, meta, strlen(meta));
        ps3cap_chunk(&w, "SPUR", PS3CAP_PHASE_OUT, gpr, SPU_JOBCAP_GPR_BYTES);
        ps3cap_chunk(&w, "LS  ", PS3CAP_PHASE_OUT, ls, SPU_JOBCAP_LS_BYTES);
        jc_write_mems(&w, &j->mem, PS3CAP_PHASE_OUT);
        ps3cap_chunk(&w, "EVTS", PS3CAP_PHASE_OUT, j->ev.p, j->ev.n);
        rc = ps3cap_close(&w);
    }
    spu_jobcap_free(j);
    return rc;
}
