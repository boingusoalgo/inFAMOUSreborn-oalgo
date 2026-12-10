/* ps3cap.h -- reader and writer for the ps3cap capture container (harness/capture/FORMAT.md).
 *
 * Single header, plain C99, no dependencies beyond libc. In exactly one translation unit:
 *     #define PS3CAP_IMPLEMENTATION
 *     #include "ps3cap.h"
 *
 * Writer: ps3cap_open / ps3cap_chunk / ps3cap_close stream chunks to a FILE*.
 * Reader: ps3cap_load reads a whole file; ps3cap_find / ps3cap_next walk its chunks.
 */
#ifndef PS3CAP_H
#define PS3CAP_H

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PS3CAP_VERSION      1u
#define PS3CAP_PHASE_IN     0u
#define PS3CAP_PHASE_OUT    1u

/* event kinds (EVTS) */
enum {
    PS3CAP_EV_READ = 1, PS3CAP_EV_WRITE = 2, PS3CAP_EV_ATOM_READ = 3, PS3CAP_EV_ATOM_WRITE = 4,
    PS3CAP_EV_CH_READ = 5, PS3CAP_EV_CH_WRITE = 6, PS3CAP_EV_CH_COUNT = 7
};

typedef struct ps3cap_ev_hdr {
    uint8_t  kind;
    uint8_t  flags;
    uint16_t ch;
    uint32_t size;
    uint64_t ea;
    uint32_t value;
    uint32_t reserved;
} ps3cap_ev_hdr;   /* 24 bytes on disk, little-endian */

typedef struct ps3cap_writer {
    FILE* f;
    int   err;
} ps3cap_writer;

typedef struct ps3cap_chunk_view {
    char           tag[5];
    uint32_t       flags;
    uint64_t       size;
    const uint8_t* data;
} ps3cap_chunk_view;

typedef struct ps3cap_file {
    uint8_t* buf;
    size_t   len;
    uint32_t version;
} ps3cap_file;

/* ---- writer ---- */
int  ps3cap_open(ps3cap_writer* w, const char* path);          /* 0 ok */
void ps3cap_chunk(ps3cap_writer* w, const char tag[4], uint32_t flags, const void* data, uint64_t size);
/* a chunk whose payload is written in pieces: begin with the total size, then ps3cap_put, then ps3cap_end */
void ps3cap_chunk_begin(ps3cap_writer* w, const char tag[4], uint32_t flags, uint64_t size);
void ps3cap_put(ps3cap_writer* w, const void* data, uint64_t size);
void ps3cap_chunk_end(ps3cap_writer* w, uint64_t size);
int  ps3cap_close(ps3cap_writer* w);                            /* 0 ok */

/* ---- reader ---- */
int  ps3cap_load(ps3cap_file* f, const char* path, char* err, size_t errlen);   /* 0 ok */
void ps3cap_free(ps3cap_file* f);
/* iterate: *pos starts at 0; returns 1 and fills v while chunks remain */
int  ps3cap_next(const ps3cap_file* f, size_t* pos, ps3cap_chunk_view* v);
/* first chunk with this tag and phase (phase < 0 = any) */
int  ps3cap_find(const ps3cap_file* f, const char tag[4], int phase, ps3cap_chunk_view* v);

/* little-endian helpers */
static inline void ps3cap_le32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static inline void ps3cap_le64(uint8_t* p, uint64_t v) { ps3cap_le32(p, (uint32_t)v); ps3cap_le32(p + 4, (uint32_t)(v >> 32)); }
static inline uint32_t ps3cap_rd32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static inline uint64_t ps3cap_rd64(const uint8_t* p) { return (uint64_t)ps3cap_rd32(p) | ((uint64_t)ps3cap_rd32(p + 4) << 32); }

static inline void ps3cap_ev_pack(uint8_t out[24], const ps3cap_ev_hdr* h)
{
    out[0] = h->kind; out[1] = h->flags; out[2] = (uint8_t)h->ch; out[3] = (uint8_t)(h->ch >> 8);
    ps3cap_le32(out + 4, h->size); ps3cap_le64(out + 8, h->ea); ps3cap_le32(out + 16, h->value); ps3cap_le32(out + 20, 0);
}
static inline void ps3cap_ev_unpack(ps3cap_ev_hdr* h, const uint8_t in[24])
{
    h->kind = in[0]; h->flags = in[1]; h->ch = (uint16_t)(in[2] | (in[3] << 8));
    h->size = ps3cap_rd32(in + 4); h->ea = ps3cap_rd64(in + 8); h->value = ps3cap_rd32(in + 16); h->reserved = ps3cap_rd32(in + 20);
}
static inline uint64_t ps3cap_pad8(uint64_t n) { return (n + 7u) & ~(uint64_t)7u; }

#ifdef __cplusplus
}
#endif
#endif /* PS3CAP_H */

/* ======================================================================================== */
#ifdef PS3CAP_IMPLEMENTATION
#ifndef PS3CAP_IMPLEMENTATION_DONE
#define PS3CAP_IMPLEMENTATION_DONE
#include <stdlib.h>
#include <string.h>

static const uint8_t ps3cap_magic[8] = { 'P', 'S', '3', 'C', 'A', 'P', '\r', '\n' };

int ps3cap_open(ps3cap_writer* w, const char* path)
{
    w->err = 0;
    w->f = fopen(path, "wb");
    if (!w->f) { w->err = 1; return -1; }
    uint8_t h[16];
    memcpy(h, ps3cap_magic, 8);
    ps3cap_le32(h + 8, PS3CAP_VERSION);
    ps3cap_le32(h + 12, 0);
    if (fwrite(h, 1, 16, w->f) != 16) w->err = 1;
    return w->err ? -1 : 0;
}

void ps3cap_chunk_begin(ps3cap_writer* w, const char tag[4], uint32_t flags, uint64_t size)
{
    if (!w->f) return;
    uint8_t h[16];
    memcpy(h, tag, 4);
    ps3cap_le32(h + 4, flags);
    ps3cap_le64(h + 8, size);
    if (fwrite(h, 1, 16, w->f) != 16) w->err = 1;
}

void ps3cap_put(ps3cap_writer* w, const void* data, uint64_t size)
{
    if (!w->f || !size) return;
    if (fwrite(data, 1, (size_t)size, w->f) != (size_t)size) w->err = 1;
}

void ps3cap_chunk_end(ps3cap_writer* w, uint64_t size)
{
    static const uint8_t z[8] = { 0 };
    const uint64_t pad = ps3cap_pad8(size) - size;
    if (pad) ps3cap_put(w, z, pad);
}

void ps3cap_chunk(ps3cap_writer* w, const char tag[4], uint32_t flags, const void* data, uint64_t size)
{
    ps3cap_chunk_begin(w, tag, flags, size);
    ps3cap_put(w, data, size);
    ps3cap_chunk_end(w, size);
}

int ps3cap_close(ps3cap_writer* w)
{
    if (!w->f) return -1;
    if (fclose(w->f) != 0) w->err = 1;
    w->f = NULL;
    return w->err ? -1 : 0;
}

int ps3cap_load(ps3cap_file* f, const char* path, char* err, size_t errlen)
{
    memset(f, 0, sizeof *f);
    FILE* fp = fopen(path, "rb");
    if (!fp) { if (err) snprintf(err, errlen, "cannot open %s", path); return -1; }
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); if (err) snprintf(err, errlen, "cannot seek %s", path); return -1; }
    long n = ftell(fp);
    if (n < 16) { fclose(fp); if (err) snprintf(err, errlen, "%s: too short for a ps3cap file", path); return -1; }
    rewind(fp);
    f->buf = (uint8_t*)malloc((size_t)n);
    if (!f->buf) { fclose(fp); if (err) snprintf(err, errlen, "out of memory (%ld bytes)", n); return -1; }
    if (fread(f->buf, 1, (size_t)n, fp) != (size_t)n) { fclose(fp); ps3cap_free(f); if (err) snprintf(err, errlen, "short read on %s", path); return -1; }
    fclose(fp);
    f->len = (size_t)n;
    if (memcmp(f->buf, ps3cap_magic, 8) != 0) { ps3cap_free(f); if (err) snprintf(err, errlen, "%s: not a ps3cap file", path); return -1; }
    f->version = ps3cap_rd32(f->buf + 8);
    if (f->version != PS3CAP_VERSION) { ps3cap_free(f); if (err) snprintf(err, errlen, "%s: unsupported version %u", path, (unsigned)f->version); return -1; }
    return 0;
}

void ps3cap_free(ps3cap_file* f)
{
    free(f->buf);
    f->buf = NULL;
    f->len = 0;
}

int ps3cap_next(const ps3cap_file* f, size_t* pos, ps3cap_chunk_view* v)
{
    size_t p = *pos ? *pos : 16;
    if (p + 16 > f->len) return 0;
    const uint8_t* h = f->buf + p;
    memcpy(v->tag, h, 4);
    v->tag[4] = 0;
    v->flags = ps3cap_rd32(h + 4);
    v->size = ps3cap_rd64(h + 8);
    if (v->size > (uint64_t)(f->len - p - 16)) return 0;   /* truncated file */
    v->data = h + 16;
    *pos = p + 16 + (size_t)ps3cap_pad8(v->size);
    return 1;
}

int ps3cap_find(const ps3cap_file* f, const char tag[4], int phase, ps3cap_chunk_view* v)
{
    size_t pos = 0;
    while (ps3cap_next(f, &pos, v))
        if (memcmp(v->tag, tag, 4) == 0 && (phase < 0 || (int)(v->flags & 1u) == phase)) return 1;
    return 0;
}
#endif /* PS3CAP_IMPLEMENTATION_DONE */
#endif /* PS3CAP_IMPLEMENTATION */
