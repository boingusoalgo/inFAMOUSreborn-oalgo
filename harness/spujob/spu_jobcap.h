/* spu_jobcap.h -- record one SPU job's inputs and effects, and replay it against other code.
 *
 * Independent of any SPU runtime: the caller passes registers (128 x 16 bytes), local store
 * (256 KB) and every guest-memory and channel interaction as plain buffers. The old port's
 * capture build (ps3recomp/runtime/spu/spu_capture_glue.c) and a new translator's runner both
 * use this file, so a capture made on one replays on the other.
 *
 * Record:  begin at job entry -> rec_read/rec_write/rec_channel for each interaction -> rec_end
 *          at job exit (writes the capture file).
 * Replay:  replay_load -> set the SPU up from meta/in_gpr/in_ls -> run the job, routing its DMA,
 *          atomics and external channels through replay_* -> replay_finish (writes the result).
 * Compare: harness/capture/capdiff.py <capture> <result>   (or two results).
 *
 * Format: harness/capture/FORMAT.md. Not thread-safe: one job object per host thread.
 */
#ifndef SPU_JOBCAP_H
#define SPU_JOBCAP_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SPU_JOBCAP_GPR_BYTES (128u * 16u)
#define SPU_JOBCAP_LS_BYTES  (256u * 1024u)

typedef struct spu_jobcap_meta {
    uint32_t entry_pc, return_pc, host_depth;
    int32_t  image_id, resident_ovl, policy_mode;
    uint32_t int_enable, event_mask, event_status, srr0, atomic_stat, mfc_tag_mask;
    uint32_t spu_id, spu_group_id;
} spu_jobcap_meta;

typedef struct spu_jobcap spu_jobcap;

/* ---- record ---- */
spu_jobcap* spu_jobcap_rec_begin(const void* gpr, const uint8_t* ls, const spu_jobcap_meta* m);
/* kind = PS3CAP_EV_READ (DMA GET) or PS3CAP_EV_ATOM_READ (GETLLAR); data = the bytes the job got */
void spu_jobcap_rec_read(spu_jobcap* j, int kind, uint32_t cmd, uint64_t ea, const void* data, uint32_t size, uint32_t stat);
/* kind = PS3CAP_EV_WRITE (DMA PUT) or PS3CAP_EV_ATOM_WRITE (PUTLLC/PUTLLUC); applied = the store took effect */
void spu_jobcap_rec_write(spu_jobcap* j, int kind, uint32_t cmd, uint64_t ea, const void* data, uint32_t size, uint32_t stat, int applied);
/* kind = PS3CAP_EV_CH_READ, PS3CAP_EV_CH_WRITE or PS3CAP_EV_CH_COUNT */
void spu_jobcap_rec_channel(spu_jobcap* j, int kind, uint32_t ch, uint32_t value);
/* writes the capture and frees j; extra_json = more "key": value pairs for META (no braces) or NULL */
int  spu_jobcap_rec_end(spu_jobcap* j, const void* gpr, const uint8_t* ls, const char* path, const char* extra_json);
uint64_t spu_jobcap_events(const spu_jobcap* j);

/* ---- replay ---- */
spu_jobcap* spu_jobcap_replay_load(const char* path, char* err, size_t errlen);
const spu_jobcap_meta* spu_jobcap_meta_of(const spu_jobcap* j);
const void*    spu_jobcap_in_gpr(const spu_jobcap* j);
const uint8_t* spu_jobcap_in_ls(const spu_jobcap* j);
/* fills dst from the captured memory; returns the number of bytes the capture does not hold
 * (zero-filled, counted as divergences). *stat = recorded atomic_stat for ATOM_READ. */
uint32_t spu_jobcap_replay_read(spu_jobcap* j, int kind, uint64_t ea, void* dst, uint32_t size, uint32_t* stat);
/* applies the store to the replay memory. For ATOM_WRITE, *applied / *stat come from the recording. */
void spu_jobcap_replay_write(spu_jobcap* j, int kind, uint32_t cmd, uint64_t ea, const void* src, uint32_t size,
                             uint32_t* stat, int* applied);
/* next recorded value of an external channel read (CH_READ) or count (CH_COUNT): 0 ok, -1 exhausted */
int  spu_jobcap_replay_chread(spu_jobcap* j, int kind, uint32_t ch, uint32_t* value);
void spu_jobcap_replay_chwrite(spu_jobcap* j, uint32_t ch, uint32_t value);
uint64_t spu_jobcap_divergences(const spu_jobcap* j);
/* writes the result and frees j */
int  spu_jobcap_replay_finish(spu_jobcap* j, const void* gpr, const uint8_t* ls, const char* path, const char* extra_json);

void spu_jobcap_free(spu_jobcap* j);

#ifdef __cplusplus
}
#endif
#endif
