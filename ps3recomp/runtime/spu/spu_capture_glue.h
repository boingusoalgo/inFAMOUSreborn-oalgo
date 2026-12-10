/* spu_capture_glue.h -- hooks of the capture build (PORT_CAPTURE=ON -> -DPS3CAP=1).
 * Without PS3CAP nothing here is declared or called: the normal build is unchanged.
 * See spu_capture_glue.c and harness/README.md. */
#ifndef SPU_CAPTURE_GLUE_H
#define SPU_CAPTURE_GLUE_H
#if defined(PS3CAP)
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
struct spu_context;
extern volatile int g_ps3cap_spu_hot;
extern volatile int g_ps3cap_on;
void ps3cap_init(void);
void ps3cap_spu_dispatch(struct spu_context* ctx, uint32_t pc);
void ps3cap_spu_after_drain(struct spu_context* ctx, uint32_t return_pc);
int  ps3cap_spu_dma(struct spu_context* spu, uint32_t lsa, uint64_t ea, uint32_t size, uint32_t cmd,
                    int (*impl)(struct spu_context*, uint32_t, uint64_t, uint32_t, uint32_t));
int  ps3cap_spu_atomic(struct spu_context* ctx, uint32_t cmd, int (*impl)(struct spu_context*, uint32_t));
int  ps3cap_spu_rdch_pre(struct spu_context* ctx, uint32_t ch, uint32_t* v);
void ps3cap_spu_rdch_post(struct spu_context* ctx, uint32_t ch, uint32_t v);
int  ps3cap_spu_rchcnt_pre(struct spu_context* ctx, uint32_t ch, uint32_t* v);
void ps3cap_spu_rchcnt_post(struct spu_context* ctx, uint32_t ch, uint32_t v);
int  ps3cap_spu_wrch(struct spu_context* ctx, uint32_t ch, uint32_t v);
int  ps3cap_replay_requested(void);
int  ps3cap_replay_main(void);
void ps3cap_on_flip(uint32_t flip);
#ifdef __cplusplus
}
#endif
#endif /* PS3CAP */
#endif
