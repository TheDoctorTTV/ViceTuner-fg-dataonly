/* data_ui.h -- The UI mask of Frame Generation in data-only mode, the payload's part.
 *
 * GTA puts the finished scene into the display buffer and then the UI on top of it, both at the
 * end of its main command buffer. The runtime puts two small passes of ours in there (fg_ui.s):
 * one keeps the brightness of the scene, one compares it with the finished frame. What differs
 * is UI, and the generator then knows instead of guessing. FW14-DATA-ONLY-RESEARCH.md, 6.10.
 *
 * This writes the passes and their commands into the generator's memory and points three import
 * slots of GTA at the runtime. Without it the generator guesses, as before. */
#ifndef VT_DATA_UI_H
#define VT_DATA_UI_H

#include <stdint.h>

/* Exists from the moment the passes go in until they have run for UI_PROVEN frames. Still there
 * at the next launch: the game or the console went down with them, so that launch goes without. */
#ifndef DATA_UI_GUARD
#define DATA_UI_GUARD "/data/vicetuner/fg_ui_trying"
#endif
#ifndef DATA_UI_FILE
#define DATA_UI_FILE "/data/vicetuner/fg_mask_%u.bin"
#endif

#define DATA_UI_CMD_DW 60u

struct data_ui_target {
    uint32_t pid;
    uint64_t base;
    uint64_t ctx;           /* the runtime's struct fg_rt_ctx */
    uint64_t code;          /* the runtime */
};

/* The commands of one step: wait for everything drawn so far, then run the pass. */
void data_ui_commands(uint32_t cmd[DATA_UI_CMD_DW], uint64_t scratch, unsigned step, unsigned buf);

void data_ui_begin(void);   /* a new session */

/* Call about twice a second while generated frames are shown. */
void data_ui_tick(const struct data_ui_target *t, unsigned long now_ms);

/* One log line about how it is doing. */
void data_ui_log(const struct data_ui_target *t);

#endif /* VT_DATA_UI_H */
