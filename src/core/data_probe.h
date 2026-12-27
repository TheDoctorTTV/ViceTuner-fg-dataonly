/* data_probe.h -- Tests whether Frame Generation can tell the UI from the scene.
 *
 * GTA puts the finished scene into the display buffer and then the UI on top of it, both at the
 * end of its main command buffer (FW14-DATA-ONLY-RESEARCH.md, section 6.10). This keeps the
 * picture's brightness from just before and just after the UI step and saves both to a file, so
 * that a PC can show which parts of the UI the step really holds.
 * It changes nothing in the picture and can be deleted together with its calls in data_fg.c. */
#ifndef VT_DATA_PROBE_H
#define VT_DATA_PROBE_H

#include <stdint.h>

/* Exists while the hooks are in the game. Still there later: the game or the console went down
 * with them, so nothing is captured any more until the file is deleted. */
#ifndef DATA_PROBE_GUARD
#define DATA_PROBE_GUARD "/data/vicetuner/fg_probe_trying"
#endif
#ifndef DATA_PROBE_FILE
#define DATA_PROBE_FILE "/data/vicetuner/fg_ui_%u.bin"
#endif

#define DATA_PROBE_CMD_DW 66u

struct data_probe_target {
    uint32_t pid;
    uint64_t base;
    uint64_t ctx;           /* the runtime's struct fg_rt_ctx */
    uint64_t code;          /* the runtime */
};

/* The commands of one capture: wait for everything drawn so far, copy, say when it is done.
 * desc: what fg_ui_main reads; ready, done: labels the GPU sets to n. */
void data_probe_commands(uint32_t cmd[DATA_PROBE_CMD_DW], uint64_t shader, uint64_t desc,
                         uint64_t ready, uint64_t done, uint32_t n);

void data_probe_begin(void);

/* Call about twice a second while generated frames are shown. */
void data_probe_tick(const struct data_probe_target *t, unsigned long now_ms);

#endif /* VT_DATA_PROBE_H */
