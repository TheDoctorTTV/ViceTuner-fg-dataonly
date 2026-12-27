/* data_probe.h -- Measures when GTA draws what, for data-only Frame Generation.
 *
 * The generator pairs the finished picture with the game's motion and depth textures. A
 * recording suggests those already belong to the next frame (FW14-DATA-ONLY-RESEARCH.md,
 * section 6.8). This finds out why, by watching from outside, and writes it to the log.
 * It changes nothing in the picture and can be deleted together with its calls in data_fg.c. */
#ifndef VT_DATA_PROBE_H
#define VT_DATA_PROBE_H

#include <stdint.h>

/* One stub per watched graphics-driver function: it counts the call, then goes on to the real
 * function. They sit behind the warm-up stubs and find their table in the 64 MB block. */
#define DATA_PROBE_STUBS     12u
#define DATA_PROBE_STUB_LEN  40u

/* Exists from the first change to the game until a few measurements went well. Still there
 * later: the game or the console went down with it, so nothing is measured any more until the
 * file is deleted. */
#ifndef DATA_PROBE_GUARD
#define DATA_PROBE_GUARD "/data/vicetuner/fg_probe_trying"
#endif

struct data_probe_target {
    uint32_t pid;
    uint64_t base;
    uint64_t ctx;           /* the runtime's struct fg_rt_ctx */
    uint64_t stubs;         /* 0 = not in the game */
    uint64_t submit_fn;     /* the real function behind the submit slot the runtime hooks */
};

/* ctx_buf_va: address of fg_rt_ctx.fg_buf_va in the game. */
void data_probe_make_stubs(uint8_t out[DATA_PROBE_STUBS * DATA_PROBE_STUB_LEN], uint64_t ctx_buf_va);

void data_probe_begin(void);

/* Call about twice a second while generated frames are shown. Every 15 s it takes 0.6 s, and
 * three times it stops the game for a fraction of a second. */
void data_probe_tick(const struct data_probe_target *t, unsigned long now_ms);

#endif /* VT_DATA_PROBE_H */
