/* data_probe.h -- Records how GTA builds a frame's graphics commands, for Frame Generation.
 *
 * The generator only sees the finished picture and has to guess what is UI in it. To tell for
 * sure it needs a copy from just before GTA draws the UI, so a place in the command buffer that
 * lies between the finished scene and the first UI draw, and a call the game makes there that
 * can be hooked (FW14-DATA-ONLY-RESEARCH.md, section 6.10). This records the calls and saves
 * the commands to a file, to be looked at on a PC.
 * It changes nothing in the picture and can be deleted together with its calls in data_fg.c. */
#ifndef VT_DATA_PROBE_H
#define VT_DATA_PROBE_H

#include <stdint.h>

/* Up to this many functions of the graphics library, one small stub each, behind a shared part.
 * They sit behind the warm-up stubs and write into free room of the generator's memory. */
#define DATA_PROBE_FUNCS     64u
#define DATA_PROBE_STUB_LEN  12u
#define DATA_PROBE_COMMON    112u
#define DATA_PROBE_CODE_LEN  (DATA_PROBE_COMMON + DATA_PROBE_FUNCS * DATA_PROBE_STUB_LEN)

/* Exists while the stubs are in the game. Still there later: the game or the console went down
 * with it, so nothing is recorded any more until the file is deleted. */
#ifndef DATA_PROBE_GUARD
#define DATA_PROBE_GUARD "/data/vicetuner/fg_probe_trying"
#endif
#ifndef DATA_PROBE_FILE
#define DATA_PROBE_FILE "/data/vicetuner/fg_cmds_%u.bin"
#endif

struct data_probe_target {
    uint32_t pid;
    uint64_t base;
    uint64_t ctx;           /* the runtime's struct fg_rt_ctx */
    uint64_t stubs;
    uint64_t submit, set_flip;  /* the runtime's hooks, as the import slots hold them */
};

/* ctx_buf_va: address of fg_rt_ctx.fg_buf_va in the game. */
void data_probe_make_stubs(uint8_t out[DATA_PROBE_CODE_LEN], uint64_t ctx_buf_va);

void data_probe_begin(void);

/* Call about twice a second while generated frames are shown. Three times it slows the game for
 * about a second and stops it for a moment. */
void data_probe_tick(const struct data_probe_target *t, unsigned long now_ms);

#endif /* VT_DATA_PROBE_H */
