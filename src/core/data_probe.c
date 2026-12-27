/* data_probe.c -- see data_probe.h.
 *
 * Two import slots of GTA are pointed at the runtime for a moment: the wait for a free display
 * buffer, which comes once at the end of a frame, and the barrier. The runtime puts one dispatch
 * in front of each of the two barriers that follow the wait, see fg_ui_release(). The results
 * stay where they are until the next capture, so the game never has to stop for them. */
#include "data_probe.h"
#include "data_fg.h"
#include "fg_runtime.h"
#include "proc_io.h"
#include "ps5_sys.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define FIRST_MS      20000u    /* after the first generated frame: loading is over */
#define EVERY_MS      15000u
#define CAPTURES      8u
#define TRIES         16u
#define POLLS         500u      /* x 2 ms */
#define CHUNK         0x4000u

/* Brightness of every second pixel of every second line from 48 on, one byte each. */
#define PIC_W         1920u
#define PIC_H         1056u
#define PIC_Y0        24u
#define PIC_BYTES     (PIC_W * PIC_H)
/* It has to fit behind the 2560x1440 motion data and behind the splat buffer of that size. */
#define GRID_BYTES    (2560u * 1440u * 4u)
static const uint32_t PIC_OFF[2] = {
    FG_BUF3_OFF + 2u * FG_HIST_BYTES + GRID_BYTES,
    FG_BUF3_OFF + FG_SAVED_MOTION_OFF + GRID_BYTES
};
_Static_assert(2u * FG_HIST_BYTES + GRID_BYTES + PIC_BYTES <= FG_SAVED_MOTION_OFF, "over the saved motion");
/* FG_BUF_BYTES of the data-only runtime */
_Static_assert(FG_BUF3_OFF + FG_SAVED_MOTION_OFF + GRID_BYTES + PIC_BYTES <= 0x05000000u, "beyond the buffer");
_Static_assert(DATA_PROBE_CMD_DW == FG_UI_DW, "one dispatch");

struct file_head {
    char magic[8];
    uint32_t w, h, y0;
    uint32_t buf, flip;         /* must be the same display buffer */
    uint32_t nop[2];
    uint32_t from[2];           /* RVA */
    uint32_t changed;           /* pixels */
};                              /* then the picture before the UI step, then the one after it */

static struct {
    int state;                  /* 0 = not started, 1 = capturing now and then, 2 = over */
    unsigned long next_ms;
    unsigned done, tries;
    struct data_fg_slot slot[2];
    uint64_t fn_nop;
} P;

/* ---- the commands ---- */

static uint32_t *put(uint32_t *p, const uint32_t *dw, uint32_t n) {
    memcpy(p, dw, n * 4u);
    return p + n;
}
#define PUT(...) do { const uint32_t dw_[] = { __VA_ARGS__ }; p = put(p, dw_, sizeof(dw_) / 4u); } while (0)
#define LO(va) ((uint32_t)(va))
#define HI(va) ((uint32_t)((va) >> 32))

/* The same packets, with the same flags, as GTA uses before it reads something it has drawn. */
void data_probe_commands(uint32_t cmd[DATA_PROBE_CMD_DW], uint64_t shader, uint64_t desc,
                         uint64_t ready, uint64_t done, uint32_t n) {
    uint32_t *p = cmd;
    PUT(0xc0004600u, 0x0000002eu);                              /* flush the colour metadata */
    PUT(0xc0064900u, 0x0000052du, 0x20010000u, LO(ready), HI(ready), n, 0u, 0u); /* and the colours */
    PUT(0xc0053c00u, 0x00000013u, LO(ready), HI(ready), n, 0xffffffffu, 0x19u);  /* wait for that */
    /* what the host has written, then the shader's caches */
    PUT(0xc0065800u, 0u, 1u, 0u, LO(desc >> 8), HI(desc >> 8), 0x19u, 0x000253a0u);
    PUT(0xc0065800u, 0x80000000u, 0u, 0u, 0u, 0u, 0x19u, 0x000203a0u);
    /* everything GTA itself sets again for each of its dispatches */
    PUT(0xc0027600u, 0x240u, LO(desc), HI(desc));               /* USER_DATA_0/1 */
    PUT(0xc0027600u, 0x20cu, LO(shader >> 8), HI(shader >> 8)); /* PGM_LO/HI */
    PUT(0xc0027600u, 0x212u, 0x402c0042u, 0x00000984u);         /* RSRC1/2: 12 VGPRs, x and y */
    PUT(0xc0017600u, 0x228u, 0u);                               /* RSRC3 */
    PUT(0xc0037600u, 0x207u, 8u, 8u, 1u);                       /* NUM_THREAD */
    PUT(0xc0031500u, PIC_W / 32u, PIC_H / 8u, 1u, 0x41u);       /* DISPATCH_DIRECT, wave64 */
    PUT(0xc0064900u, 0x0630e528u, 0x20010000u, LO(done), HI(done), n, 0u, 0u); /* to memory */
    while (p < cmd + DATA_PROBE_CMD_DW)
        *p++ = 0x80000000u;
}

/* As fill_swap_tsharp() in fg_runtime.c, for 3840x2160. */
static void picture_desc(uint32_t d[10], uint64_t pic, int sdr, uint64_t dst) {
    const uint32_t desc[10] = {
        LO(pic >> 8), (sdr ? 0xc3800000u : 0xc3200000u) | HI(pic >> 8), (3839u >> 2) | (2159u << 14),
        0x91b00facu, 0u, 0x00700000u, 0u, 0u, LO(dst), HI(dst)
    };
    memcpy(d, desc, sizeof(desc));
}

/* ---- one capture ---- */

static int swap(const struct data_probe_target *t, int in) {
    struct data_fg_slot h[2];
    unsigned i;
    for (i = 0; i < 2u; i++)
        h[i] = in ? P.slot[i] : (struct data_fg_slot){ P.slot[i].slot, P.slot[i].to, P.slot[i].from };
    return data_fg_swap_imports(t->pid, h, 2u);
}

static int put32(const struct data_probe_target *t, uint64_t va, uint32_t v) {
    return !proc_write(t->pid, va, (const uint8_t *)&v, 4u);
}

static int read_picture(const struct data_probe_target *t, uint64_t va, uint8_t *out) {
    uint32_t k;
    for (k = 0; k < PIC_BYTES; k += CHUNK)
        if (proc_read(t->pid, va + k, out + k, PIC_BYTES - k < CHUNK ? PIC_BYTES - k : CHUNK))
            return 0;
    return 1;
}

/* Everything the runtime and the shader need. Written while the hooks are not in. */
static int prepare(const struct data_probe_target *t, const struct fg_rt_ctx *c, uint32_t n) {
    const uint64_t scratch = c->fg_buf_va + FG_SCRATCH_OFF;
    static struct fg_ui ui, back;
    uint32_t d[10], dback[10], s, b;
    memset(&ui, 0, sizeof(ui));
    ui.fn_wait = P.slot[0].from;
    ui.fn_release = P.slot[1].from;
    ui.fn_nop = P.fn_nop;
    ui.flip = ~0u;
    for (s = 0; s < 2u; s++)
        for (b = 0; b < 2u; b++) {
            const uint64_t desc = scratch + FG_UI_DESC_OFF + (s * 2u + b) * 0x100u;
            picture_desc(d, c->swap_bufs[b], (c->reg_state & FG_BUFFER_SDR) != 0u, c->fg_buf_va + PIC_OFF[s]);
            if (proc_write(t->pid, desc, (const uint8_t *)d, sizeof(d)) ||
                proc_read(t->pid, desc, (uint8_t *)dback, sizeof(dback)) || memcmp(d, dback, sizeof(d)))
                return 0;
            data_probe_commands(ui.cmd[s][b], scratch + FG_SHADER_OFF + FG_UI_PGM, desc,
                                scratch + FG_UI_LABEL_OFF + s * 0x40u,
                                scratch + FG_UI_LABEL_OFF + 0x80u + s * 0x40u, n);
        }
    for (s = 0; s < 4u; s++)
        if (!put32(t, scratch + FG_UI_LABEL_OFF + s * 0x40u, 0u))
            return 0;
    return !proc_write(t->pid, scratch + FG_UI_OFF, (const uint8_t *)&ui, sizeof(ui)) &&
           !proc_read(t->pid, scratch + FG_UI_OFF, (uint8_t *)&back, sizeof(back)) && !memcmp(&ui, &back, sizeof(ui));
}

/* What changed between the two, for the log: how much, and in which part of the screen. */
static uint32_t compare(const uint8_t *a, const uint8_t *b) {
    uint32_t x, y, all = 0u, map = 0u, x0 = PIC_W, x1 = 0u, y0 = PIC_H, y1 = 0u;
    for (y = 0; y < PIC_H; y++)
        for (x = 0; x < PIC_W; x++) {
            int d = (int)a[y * PIC_W + x] - (int)b[y * PIC_W + x];
            if (d >= -3 && d <= 3)
                continue;
            all++;
            map += x < PIC_W / 4u && y > PIC_H * 2u / 3u;
            x0 = x < x0 ? x : x0;
            x1 = x > x1 ? x : x1;
            y0 = y < y0 ? y : y0;
            y1 = y;
        }
    if (all)
        logmsg("INFO", "fg_ui: the UI step changed %.2f%% of the picture, x %u..%u, y %u..%u; %.2f%% of the corner with the minimap",
               100.0 * all / PIC_BYTES, x0 * 2u, x1 * 2u, (y0 + PIC_Y0) * 2u, (y1 + PIC_Y0) * 2u,
               100.0 * map / (PIC_W / 4u * (PIC_H - PIC_H * 2u / 3u - 1u)));
    else
        logmsg("INFO", "fg_ui: the UI step changed nothing");
    return all;
}

static int save(const struct file_head *h, const uint8_t *pics) {
    char name[64];
    FILE *f;
    int ok;
    snprintf(name, sizeof(name), DATA_PROBE_FILE, P.done + 1u);
    f = fopen(name, "wb");
    ok = f && fwrite(h, sizeof(*h), 1u, f) == 1u && fwrite(pics, PIC_BYTES, 2u, f) == 2u;
    if (f && fclose(f))
        ok = 0;
    return ok;
}

/* Returns 0 when nothing more should be tried. */
static int capture(const struct data_probe_target *t, const struct fg_rt_ctx *c) {
    const uint64_t ui_va = c->fg_buf_va + FG_SCRATCH_OFF + FG_UI_OFF;
    const uint64_t done_va = c->fg_buf_va + FG_SCRATCH_OFF + FG_UI_LABEL_OFF + 0x80u;
    const uint32_t n = P.tries + 1u;
    struct fg_ui ui;
    struct file_head h;
    uint32_t i, done[2] = { 0u, 0u };
    uint8_t *pics;
    int in, out, finished, ok = 0;

    if (!prepare(t, c, n)) {
        logmsg("WARN", "fg_ui: the commands could not be written");
        return 0;
    }
    memset(&ui, 0, sizeof(ui));
    if (!swap(t, 1)) {
        logmsg("WARN", "fg_ui: the hooks could not be set");
        return 0;
    }
    in = put32(t, ui_va + offsetof(struct fg_ui, arm), 1u);
    for (i = 0; in && i < POLLS && !(done[0] == n && done[1] == n && ui.flip != ~0u); i++) {
        usleep(2000);
        if (proc_read(t->pid, ui_va, (uint8_t *)&ui, offsetof(struct fg_ui, cmd)) ||
            proc_read(t->pid, done_va, (uint8_t *)&done[0], 4u) ||
            proc_read(t->pid, done_va + 0x40u, (uint8_t *)&done[1], 4u))
            break;
    }
    out = swap(t, 0) || swap(t, 0);
    if (!out)
        logmsg("WARN", "fg_ui: the hooks could not be taken out; they stay until the game restarts");

    memset(&h, 0, sizeof(h));
    memcpy(h.magic, "FGUI1", 6u);
    h.w = PIC_W;
    h.h = PIC_H;
    h.y0 = PIC_Y0;
    h.buf = ui.buf;
    h.flip = ui.flip;
    for (i = 0; i < 2u; i++) {
        h.nop[i] = ui.nop[i];
        h.from[i] = ui.from[i] ? (uint32_t)(ui.from[i] - t->base) : 0u;
    }
    logmsg("INFO", "fg_ui: arm %u, step %u, buffer %u, shown %d, room 0x%x 0x%x, called from 0x%x 0x%x, done %u %u of %u",
           ui.arm, ui.step, ui.buf, (int)ui.flip, h.nop[0], h.nop[1], h.from[0], h.from[1], done[0], done[1], n);
    finished = done[0] == n && done[1] == n;
    if (finished && (pics = malloc(2u * PIC_BYTES)) != NULL) {
        ok = read_picture(t, c->fg_buf_va + PIC_OFF[0], pics) &&
             read_picture(t, c->fg_buf_va + PIC_OFF[1], pics + PIC_BYTES);
        if (ok) {
            h.changed = compare(pics, pics + PIC_BYTES);
            ok = save(&h, pics);
        }
        free(pics);
    }
    logmsg(ok ? "OK" : "WARN", "fg_ui: picture %u %s", P.done + 1u, ok ? "saved" : "NOT saved");
    P.done += ok != 0;
    if ((ui.nop[0] | ui.nop[1]) != 0u || !ui.step)
        /* Commands may have gone in without ever finishing: whatever that was, not again. */
        return out && (finished || !ui.step);
    P.tries = TRIES; /* no room in the command buffer, so nothing was put there; no use trying more */
    return out;
}

/* ---- the schedule ---- */

static int guard_on(void) {
    FILE *f = fopen(DATA_PROBE_GUARD, "w");
    if (!f)
        return 0;
    fsync(fileno(f));
    fclose(f);
    return 1;
}

static int find_functions(const struct data_probe_target *t) {
    static const char *const names[2] = { "sceAgcDcbWaitUntilSafeForRendering", "sceAgcCbReleaseMem" };
    static const uint32_t entry[2] = { FG_ENTRY_UI_WAIT, FG_ENTRY_UI_RELEASE };
    unsigned i;
    if (!data_fg_read_imports(t->pid, t->base))
        return 0;
    for (i = 0; i < 2u; i++) {
        uint64_t fn = proc_sym(t->pid, "libSceAgc", names[i]);
        uint64_t at = fn ? data_fg_import_slot(t->base, fn) : 0u;
        if (!at)
            return 0;
        P.slot[i] = (struct data_fg_slot){ at, fn, t->code + entry[i] };
    }
    P.fn_nop = proc_sym(t->pid, "libSceAgc", "sceAgcCbNop");
    return P.fn_nop != 0u;
}

/* The two free places are only free with this picture and motion size. */
static int sizes_fit(const struct data_probe_target *t, const struct fg_rt_ctx *c) {
    uint32_t td[4] = { 0u };
    if (c->swap_w != 3840u || c->swap_h != 2160u || !c->swap_bufs[0] || !c->swap_bufs[1] ||
        proc_read(t->pid, c->fg_buf_va + FG_SCRATCH_OFF + FG_VEL_TD_OFF, (uint8_t *)td, sizeof(td)))
        return 0;
    return ((((td[2] & 0xfffu) << 2) | (td[1] >> 30)) + 1u) == 2560u && ((td[2] >> 14) & 0x3fffu) + 1u == 1440u;
}

void data_probe_begin(void) { memset(&P, 0, sizeof(P)); }

void data_probe_tick(const struct data_probe_target *t, unsigned long now) {
    struct fg_rt_ctx c;
    int go_on;

    if (P.state == 2)
        return;
    if (!P.next_ms)
        P.next_ms = now + FIRST_MS;
    if (now < P.next_ms)
        return;
    P.next_ms = now + EVERY_MS;
    memset(&c, 0, sizeof(c));
    if (proc_read(t->pid, t->ctx, (uint8_t *)&c, sizeof(c)) || !c.fg_buf_va || !(c.reg_state & FG_BUFFER_REGISTERED))
        return;
    if (!P.state) {
        P.state = 2;
        if (access(DATA_PROBE_GUARD, F_OK) == 0) {
            logmsg("WARN", "fg_ui: the last capture did not end well; off. To try again, delete %s", DATA_PROBE_GUARD);
            return;
        }
        if (!find_functions(t)) {
            logmsg("WARN", "fg_ui: the import slots were not found; nothing is captured");
            return;
        }
        P.state = 1;
    }
    if (!sizes_fit(t, &c)) {
        logmsg("INFO", "fg_ui: needs a 3840x2160 picture with 2560x1440 motion");
        P.state = 2;
        return;
    }
    if (!guard_on()) {
        P.state = 2;
        return;
    }
    ps5_log_flush(); /* if the game or console dies now, the log says where */
    go_on = capture(t, &c);
    if (go_on)
        remove(DATA_PROBE_GUARD);
    P.tries++;
    if (!go_on || P.done == CAPTURES || P.tries >= TRIES) {
        P.state = 2;
        logmsg("OK", "fg_ui: THE UI TEST IS DONE (%u pictures)", P.done);
        notify("UI test done: %u of %u pictures saved", P.done, CAPTURES);
    } else if (P.done) {
        notify("UI test: picture %u of %u saved, next one in 15 s", P.done, CAPTURES);
    }
    ps5_log_flush();
}
