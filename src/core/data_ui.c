/* data_ui.c -- see data_ui.h. */
#include "data_ui.h"
#include "data_fg.h"
#include "fg_runtime.h"
#include "fg_ui_shader_blob.h"
#include "proc_io.h"
#include "ps5_sys.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define UI_PROVEN     300u      /* frames: 10 s */
#define CHUNK         0x4000u
#define MEASURE       0         /* 1 = saves the masks now and then, to be looked at on a PC */
#define DUMP_FIRST_MS 20000u
#define DUMP_EVERY_MS 20000u
#define DUMPS         6u

_Static_assert(DATA_UI_CMD_DW == FG_UI_DW, "one step");
_Static_assert(sizeof(FG_UI_SHADER_BLOB) <= FG_UI_SHADER_MAX && sizeof(FG_UI_SHADER_BLOB) > FG_UI_MASK_PGM, "fg_ui.s");
_Static_assert(FG_UI_DESC_OFF + 0x1000u == FG_UI_SHADER_OFF, "one range for the cache");

enum { ST_NEW = 0, ST_ON = 1, ST_OFF = 2 };
static struct {
    int state;
    int guard;                  /* the file is ours and still there */
    struct data_fg_slot slot[3];
    uint64_t fn_nop;
    unsigned long dump_ms;
    unsigned dumps;
} U;

/* ---- the commands ---- */

#define PUT(...) do { const uint32_t dw_[] = { __VA_ARGS__ }; memcpy(p, dw_, sizeof(dw_)); p += sizeof(dw_) / 4u; } while (0)
#define LO(va) ((uint32_t)(va))
#define HI(va) ((uint32_t)((va) >> 32))

/* The same packets, with the same flags, as GTA uses before it reads something it has drawn.
 * The two zeros marked "number" are filled in by the runtime. */
void data_ui_commands(uint32_t cmd[DATA_UI_CMD_DW], uint64_t scratch, unsigned step, unsigned buf) {
    const uint64_t ready = scratch + FG_UI_LABEL_OFF + step * 0x40u;
    const uint64_t descs = scratch + FG_UI_DESC_OFF, desc = descs + (step * 2u + buf) * 0x100u;
    const uint64_t pgm = scratch + FG_UI_SHADER_OFF + (step ? FG_UI_MASK_PGM : 0u);
    uint32_t *p = cmd;
    PUT(0xc0004600u, 0x0000002eu);                              /* flush the colour metadata */
    PUT(0xc0064900u, 0x0000052du, 0x20010000u, LO(ready), HI(ready), 0u /* number */, 0u, 0u); /* and the colours */
    PUT(0xc0053c00u, 0x00000013u, LO(ready), HI(ready), 0u /* number */, 0xffffffffu, 0x19u);  /* wait for that */
    /* what the host has written, then the shader's caches */
    PUT(0xc0065800u, 0u, (FG_UI_SHADER_OFF + FG_UI_SHADER_MAX - FG_UI_DESC_OFF) >> 8, 0u,
        LO(descs >> 8), HI(descs >> 8), 0x19u, 0x000253a0u);
    PUT(0xc0065800u, 0x80000000u, 0u, 0u, 0u, 0u, 0x19u, 0x000203a0u);
    /* everything GTA itself sets again for each of its dispatches */
    PUT(0xc0027600u, 0x240u, LO(desc), HI(desc));               /* USER_DATA_0/1 */
    PUT(0xc0027600u, 0x20cu, LO(pgm >> 8), HI(pgm >> 8));       /* PGM_LO/HI */
    PUT(0xc0027600u, 0x212u, 0x402c0048u, 0x00000984u);         /* RSRC1/2: 36 VGPRs, x and y */
    PUT(0xc0017600u, 0x228u, 0u);                               /* RSRC3 */
    PUT(0xc0037600u, 0x207u, 8u, 8u, 1u);                       /* NUM_THREAD */
    PUT(0xc0031500u, step ? 30u : 60u, step ? 34u : 135u, 1u, 0x41u); /* DISPATCH_DIRECT, wave64 */
    PUT(0xc0004600u, 0x00000407u);                              /* done before anything else draws */
    while (p < cmd + DATA_UI_CMD_DW)
        *p++ = 0x80000000u;
}

/* What fg_ui.s reads; the T# as fill_swap_tsharp() in fg_runtime.c makes it, for 3840x2160. */
static void make_desc(uint32_t d[16], uint64_t pic, int sdr, uint64_t buffer, unsigned buf) {
    const uint32_t desc[16] = {
        LO(pic >> 8), (sdr ? 0xc3800000u : 0xc3200000u) | HI(pic >> 8), (3839u >> 2) | (2159u << 14),
        0x91b00facu, 0u, 0x00700000u, 0u, 0u,
        LO(buffer), HI(buffer), FG_UI_FREE_A, FG_UI_FREE_B - FG_UI_CLEAN_A, FG_UI_CLEAN_A, FG_UI_MASK_OFF(buf), 0u, 0u
    };
    memcpy(d, desc, sizeof(desc));
}

/* ---- into the game ---- */

static int put(const struct data_ui_target *t, uint64_t va, const void *src, uint32_t len) {
    static uint8_t back[0x1000];
    memset(back, 0xa5, sizeof(back));
    return len <= sizeof(back) && !proc_write(t->pid, va, (const uint8_t *)src, len) &&
           !proc_read(t->pid, va, back, len) && !memcmp(back, src, len);
}

static uint64_t ui_va(const struct fg_rt_ctx *c) { return c->fg_buf_va + FG_SCRATCH_OFF + FG_UI_OFF; }

static int set_on(const struct data_ui_target *t, const struct fg_rt_ctx *c, uint32_t on) {
    return put(t, ui_va(c) + offsetof(struct fg_ui, on), &on, 4u);
}

/* Everything the runtime and the passes need, except the switch. */
static int prepare(const struct data_ui_target *t, const struct fg_rt_ctx *c) {
    const uint64_t scratch = c->fg_buf_va + FG_SCRATCH_OFF;
    static struct fg_ui ui;
    uint32_t d[16];
    unsigned step, buf;
    memset(&ui, 0, sizeof(ui));
    ui.fn_wait = U.slot[0].from;
    ui.fn_release = U.slot[1].from;
    ui.fn_acquire = U.slot[2].from;
    ui.fn_nop = U.fn_nop;
    ui.pic[0] = c->swap_bufs[0];
    ui.pic[1] = c->swap_bufs[1];
    for (step = 0; step < 2u; step++)
        for (buf = 0; buf < 2u; buf++) {
            make_desc(d, c->swap_bufs[buf], (c->reg_state & FG_BUFFER_SDR) != 0u, c->fg_buf_va, buf);
            if (!put(t, scratch + FG_UI_DESC_OFF + (step * 2u + buf) * 0x100u, d, sizeof(d)))
                return 0;
            data_ui_commands(ui.cmd[step][buf], scratch, step, buf);
        }
    return put(t, scratch + FG_UI_SHADER_OFF, FG_UI_SHADER_BLOB, sizeof(FG_UI_SHADER_BLOB)) &&
           put(t, scratch + FG_UI_OFF, &ui, sizeof(ui));
}

static int find_functions(const struct data_ui_target *t) {
    static const char *const names[3] = { "sceAgcDcbWaitUntilSafeForRendering", "sceAgcCbReleaseMem",
                                          "sceAgcDcbAcquireMem" };
    static const uint32_t entry[3] = { FG_ENTRY_UI_WAIT, FG_ENTRY_UI_RELEASE, FG_ENTRY_UI_ACQUIRE };
    unsigned i;
    if (!data_fg_read_imports(t->pid, t->base))
        return 0;
    for (i = 0; i < 3u; i++) {
        uint64_t fn = proc_sym(t->pid, "libSceAgc", names[i]);
        uint64_t at = fn ? data_fg_import_slot(t->base, fn) : 0u;
        if (!at)
            return 0;
        U.slot[i] = (struct data_fg_slot){ at, fn, t->code + entry[i] };
    }
    U.fn_nop = proc_sym(t->pid, "libSceAgc", "sceAgcCbNop");
    return U.fn_nop != 0u;
}

/* The room for the data is only free with this picture and motion size. */
static int sizes_fit(const struct data_ui_target *t, const struct fg_rt_ctx *c) {
    uint32_t td[4] = { 0u };
    if (c->swap_w != 3840u || c->swap_h != 2160u || !c->swap_bufs[0] || !c->swap_bufs[1] ||
        proc_read(t->pid, c->fg_buf_va + FG_SCRATCH_OFF + FG_VEL_TD_OFF, (uint8_t *)td, sizeof(td)))
        return 0;
    return ((((td[2] & 0xfffu) << 2) | (td[1] >> 30)) + 1u) == 2560u && ((td[2] >> 14) & 0x3fffu) + 1u == 1440u;
}

static int guard_on(void) {
    FILE *f = fopen(DATA_UI_GUARD, "w");
    if (!f)
        return 0;
    fsync(fileno(f));
    fclose(f);
    U.guard = 1;
    return 1;
}

static void guard_off(void) {
    if (U.guard)
        remove(DATA_UI_GUARD);
    U.guard = 0;
}

static void start(const struct data_ui_target *t, const struct fg_rt_ctx *c) {
    const char *why = NULL;
    U.state = ST_OFF;
    if (access(DATA_UI_GUARD, F_OK) == 0) {
        remove(DATA_UI_GUARD);
        logmsg("WARN", "fg_ui: the last launch with the UI mask did not last; this one goes without. The next one tries again");
        return;
    }
    if (!sizes_fit(t, c))
        why = "needs a 3840x2160 picture with 2560x1440 motion";
    else if (!find_functions(t))
        why = "the import slots were not found";
    else if (!prepare(t, c))
        why = "the passes could not be written";
    else if (!guard_on())
        why = "no guard file";
    if (!why) {
        ps5_log_flush(); /* if the game or console dies now, the log says where */
        if (!data_fg_swap_imports(t->pid, U.slot, 3u))
            why = "the hooks could not be set";
        else if (!set_on(t, c, 1u))
            why = "it could not be switched on";
    }
    if (why) {
        guard_off();
        logmsg("WARN", "fg_ui: no UI mask: %s", why);
    } else {
        U.state = ST_ON;
        logmsg("OK", "fg_ui: the UI mask is on");
    }
    ps5_log_flush();
}

/* Both masks and what the runtime says, about 0.5 MB. */
static void dump(const struct data_ui_target *t, const struct fg_rt_ctx *c, const struct fg_ui *ui) {
    uint8_t *m = malloc(2u * FG_UI_MASK_BYTES);
    char name[64];
    uint32_t b, k;
    FILE *f;
    int ok = m != NULL;
    for (b = 0; ok && b < 2u; b++)
        for (k = 0; ok && k < FG_UI_MASK_BYTES; k += CHUNK)
            ok = !proc_read(t->pid, c->fg_buf_va + FG_UI_MASK_OFF(b) + k, m + b * FG_UI_MASK_BYTES + k,
                            FG_UI_MASK_BYTES - k < CHUNK ? FG_UI_MASK_BYTES - k : CHUNK);
    snprintf(name, sizeof(name), DATA_UI_FILE, ++U.dumps);
    if (ok && (f = fopen(name, "wb")) != NULL) {
        ok = fwrite(ui, offsetof(struct fg_ui, cmd), 1u, f) == 1u && fwrite(m, FG_UI_MASK_BYTES, 2u, f) == 2u;
        fclose(f);
        logmsg("INFO", "fg_ui: masks %u %s", U.dumps, ok ? "saved" : "not saved");
    }
    free(m);
}

static int read_ui(const struct data_ui_target *t, struct fg_rt_ctx *c, struct fg_ui *ui) {
    memset(c, 0, sizeof(*c));
    memset(ui, 0, sizeof(*ui));
    return !proc_read(t->pid, t->ctx, (uint8_t *)c, sizeof(*c)) && c->fg_buf_va &&
           !proc_read(t->pid, ui_va(c), (uint8_t *)ui, offsetof(struct fg_ui, cmd));
}

void data_ui_begin(void) {
    /* The guard file stays if the last session ended before the passes had proven themselves. */
    memset(&U, 0, sizeof(U));
}

void data_ui_tick(const struct data_ui_target *t, unsigned long now) {
    struct fg_rt_ctx c;
    struct fg_ui ui;
    if (U.state == ST_OFF || !read_ui(t, &c, &ui) || !(c.reg_state & FG_BUFFER_REGISTERED))
        return;
    if (U.state == ST_NEW) {
        start(t, &c);
        U.dump_ms = now + DUMP_FIRST_MS;
        return;
    }
    if (U.guard && ui.frames >= UI_PROVEN)
        guard_off();
    if (ui.pic[0] != c.swap_bufs[0] || ui.pic[1] != c.swap_bufs[1]) {
        /* New display buffers. The runtime has stopped by itself; nothing it put in uses these. */
        usleep(100000);
        if (sizes_fit(t, &c) && prepare(t, &c) && set_on(t, &c, 1u))
            logmsg("INFO", "fg_ui: made again for new display buffers");
        else
            U.state = ST_OFF;
        return;
    }
    if (MEASURE && U.dumps < DUMPS && now >= U.dump_ms) {
        U.dump_ms = now + DUMP_EVERY_MS;
        dump(t, &c, &ui);
    }
}

void data_ui_log(const struct data_ui_target *t) {
    struct fg_rt_ctx c;
    struct fg_ui ui;
    static uint32_t m[CHUNK / 4u];
    uint32_t k, i, set = 0u;
    if (U.state != ST_ON || !read_ui(t, &c, &ui))
        return;
    for (k = 0; k < FG_UI_MASK_BYTES; k += CHUNK) {
        uint32_t len = FG_UI_MASK_BYTES - k < CHUNK ? FG_UI_MASK_BYTES - k : CHUNK;
        if (proc_read(t->pid, c.fg_buf_va + FG_UI_MASK_OFF(ui.buf & 1u) + k, (uint8_t *)m, len))
            return;
        for (i = 0; i < len / 4u; i += 2u)
            set += (uint32_t)__builtin_popcount(m[i]);
    }
    logmsg("INFO", "fg_ui: %u of %u frames have a mask, UI on %.1f%% of the screen (argument %u, room 0x%x)",
           ui.masked, ui.frames, 100.0 * set / (1920.0 * 1080.0), ui.arg, ui.nop);
}
