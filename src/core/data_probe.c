/* data_probe.c -- see data_probe.h.
 *
 * Every measurement looks at the running game as often as it can for 0.6 s: the runtime's own
 * counters, the label the GPU writes when a frame is finished, and a few bytes of the depth,
 * motion and picture memory. What changed between two looks becomes an event with a time.
 *
 * Three times it also stops the game for a moment while the passes run and saves a band of
 * exactly what they work on, so the textures can be laid over the pictures on a PC. */
#include "data_probe.h"
#include "data_fg.h"
#include "fg_runtime.h"
#include "fg_sched.h"
#include "proc_io.h"
#include "ps5_sys.h"

#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define FIRST_MS      15000u    /* after the first generated frame: loading is over */
#define EVERY_MS      15000u
#define LOOK_US       600000u
#define PROVEN        3u        /* measurements until the guard file goes */
#define ENOUGH        10u       /* measurements with a moving camera */
#define MOST          60u
#define SAMPLE        256u
#define TEX_MAX       2u        /* addresses followed per texture */
#define EVENTS_MAX    4096u
#define WALK_WINDOW   1024u     /* dwords per read */
#define WALK_MAX      65536u    /* dwords in all */
#define SHOWN_FRAMES  2u        /* written out event by event */
#define DUMPS         3u
#define DUMP_TRIES    8u
#define DUMP_CHUNK    0x4000u
#define DUMP_FILE     "/data/vicetuner/fg_dump_%u.bin"
#define EVICT_PAGE    0x4000u
#define EVICT_PAGES   512u      /* 8 MB: twice the 4 MB cache a core sees */

/* The start of the scratch area, exactly as it lies in the game. */
struct counted { uint32_t calls, pad; uint64_t fn, a0, a1; };
struct scratch {
    struct counted fn[DATA_PROBE_STUBS];
    uint32_t vel[8], dep[8];
    uint32_t fence, pad[15];
    struct fg_pace_ctl sched;
};
_Static_assert(sizeof(struct counted) == 32u, "the stubs count on it");
_Static_assert(offsetof(struct scratch, vel) == FG_VEL_TD_OFF, "scratch layout");
_Static_assert(offsetof(struct scratch, dep) == FG_DEP_TD_OFF, "scratch layout");
_Static_assert(offsetof(struct scratch, fence) == FG_FENCE_OFF, "scratch layout");
_Static_assert(offsetof(struct scratch, sched) == FG_SCHED_OFF, "scratch layout");
_Static_assert(offsetof(struct counted, fn) == 8u && offsetof(struct counted, a0) == 16u, "the stubs count on it");

static const char DRIVER[] = "libSceAgcDriver", AGC[] = "libSceAgc";
static const struct { const char *lib, *name; } NAMES[] = {
    { DRIVER, "sceAgcDriverSubmitDcb" },          { DRIVER, "sceAgcDriverSubmitAcb" },
    { DRIVER, "sceAgcDriverSubmitMultiDcbs" },    { DRIVER, "sceAgcDriverSubmitMultiAcbs" },
    { DRIVER, "sceAgcDriverSubmitCommandBuffer" },
    { DRIVER, "sceAgcDriverSubmitMultiCommandBuffers" },
    { DRIVER, "sceAgcDriverSubmitMultiCommandBuffersDirect" },
    { DRIVER, "sceAgcDriverAgrSubmitDcb" },       { DRIVER, "sceAgcDriverAgrSubmitMultiDcbs" },
    { DRIVER, "sceAgcDriverSuspendPointSubmit" }, { DRIVER, "sceAgcDriverSuspendPointSubmitDirect" },
    { DRIVER, "sceAgcDriverIDHSSubmit" },
    { AGC, "sceAgcSuspendPoint" },                { AGC, "sceAgcSuspendPointAndCheckStatus" }
};
#define NAMES_N (sizeof(NAMES) / sizeof(NAMES[0]))

enum what { FLIP, SUBMIT, FINISHED, PASS, PASSED, RELEASE, EXECUTE, DEPTH, MOTION, PICTURE, CALL };
struct event { uint32_t us, look; uint16_t what, arg; };

struct spot {               /* a few bytes of a texture */
    uint64_t va;
    uint16_t what, arg;
    uint8_t last[SAMPLE];
};

static struct {
    int state;              /* 0 = not started, 1 = measuring, 2 = over */
    unsigned long next_ms;
    unsigned runs, moving;
    unsigned fn_n;
    const char *fn_name[DATA_PROBE_STUBS];
    uint64_t tex[2][TEX_MAX];   /* depth, motion */
    unsigned tex_n[2];
    int guard;
    unsigned dumps;
} P;

static volatile uint8_t *g_evict;
static struct event g_ev[EVENTS_MAX];
static unsigned g_ev_n;
static struct spot g_spot[2u * TEX_MAX + 2u];
static unsigned g_spot_n;

/* ---- the stubs ---- */

/*   mov r11, &ctx->fg_buf_va; mov r11, [r11]; add r11, table entry
 *   mov [r11+16], rdi; mov [r11+24], rsi; lock inc dword [r11]; jmp [r11+8]
 * Only r11 and the flags change, which every call may change anyway. */
void data_probe_make_stubs(uint8_t out[DATA_PROBE_STUBS * DATA_PROBE_STUB_LEN], uint64_t ctx_buf_va) {
    unsigned i;
    memset(out, 0xcc, DATA_PROBE_STUBS * DATA_PROBE_STUB_LEN);
    for (i = 0; i < DATA_PROBE_STUBS; i++) {
        uint8_t *p = out + i * DATA_PROBE_STUB_LEN;
        uint32_t entry = (uint32_t)FG_SCRATCH_OFF + i * (uint32_t)sizeof(struct counted);
        memcpy(p, "\x49\xbb", 2u);
        memcpy(p + 2, &ctx_buf_va, 8u);
        memcpy(p + 10, "\x4d\x8b\x1b\x49\x81\xc3", 6u);
        memcpy(p + 16, &entry, 4u);
        memcpy(p + 20, "\x49\x89\x7b\x10\x49\x89\x73\x18\xf0\x41\xff\x03\x41\xff\x63\x08", 16u);
    }
}

/* ---- small helpers ---- */

static uint64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000ull + (uint64_t)t.tv_nsec / 1000ull;
}

/* Collects short pieces into log lines of a readable length. */
static char g_line[232];
static size_t g_len;

static void line_end(void) {
    if (g_len)
        logmsg("INFO", "fg_probe: %s", g_line);
    g_len = 0;
}

__attribute__((format(printf, 1, 2)))
static void line_add(const char *fmt, ...) {
    char piece[160];
    size_t n;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(piece, sizeof(piece), fmt, ap);
    va_end(ap);
    n = strlen(piece);
    if (g_len + n >= sizeof(g_line)) {
        line_end();
        memcpy(g_line, "  ", 3u);
        g_len = 2u;
    }
    memcpy(g_line + g_len, piece, n + 1u);
    g_len += n;
}

static int plausible(uint64_t va) { return va >> 20 && !(va >> 47); }

static int read_scratch(const struct data_probe_target *t, uint64_t buf, struct scratch *s) {
    return !proc_read(t->pid, buf + FG_SCRATCH_OFF, (uint8_t *)s, sizeof(*s));
}

static uint64_t tex_va(const uint32_t *td) { return ((uint64_t)(td[1] & 0xffu) << 40) | ((uint64_t)td[0] << 8); }

/* The GPU writes past the processor's caches, and reads of another process may come out of
 * them. So before each look, push the lines about to be read out: load as many others that
 * compete for the same places, which are those at the same offset within a 16 KB page. */
static void evict(uint32_t offset, uint32_t len) {
    uint32_t page, at;
    if (!g_evict)
        return;
    offset &= EVICT_PAGE - 64u;
    for (page = 0; page < EVICT_PAGES; page++)
        for (at = offset; at < offset + len && at < EVICT_PAGE; at += 64u)
            (void)g_evict[page * EVICT_PAGE + at];
}

/* ---- which functions hand work to the GPU ---- */

static void find_functions(const struct data_probe_target *t, uint64_t buf) {
    struct counted table[DATA_PROBE_STUBS], back[DATA_PROBE_STUBS];
    uint64_t slot[DATA_PROBE_STUBS], known[NAMES_N], other;
    unsigned i, k, shown = 0;
    int ok;

    memset(table, 0, sizeof(table));
    memset(known, 0, sizeof(known));
    if (!data_fg_read_imports(t->pid, t->base)) {
        logmsg("WARN", "fg_probe: the import table could not be read");
        return;
    }
    for (i = 0; i < NAMES_N; i++) {
        uint64_t fn = proc_sym(t->pid, NAMES[i].lib, NAMES[i].name), at;
        known[i] = fn;
        if (!fn)
            continue;
        if (fn == t->submit_fn) {
            logmsg("INFO", "fg_probe: the runtime's submit hook is on %s", NAMES[i].name);
            continue;
        }
        at = data_fg_import_slot(t->base, fn);
        if (!at)
            continue;
        logmsg("INFO", "fg_probe: GTA imports %s (slot 0x%x)%s", NAMES[i].name, (unsigned)(at - t->base),
               P.fn_n < DATA_PROBE_STUBS && t->stubs ? "" : ", not counted");
        if (P.fn_n == DATA_PROBE_STUBS || !t->stubs)
            continue;
        slot[P.fn_n] = at;
        table[P.fn_n].fn = fn;
        P.fn_name[P.fn_n++] = NAMES[i].name;
    }
    /* Imports from the same driver that none of the names fits. */
    for (i = 0; i < DATA_FG_IMPORTS; i++) {
        uint64_t lo, hi;
        uint32_t prot;
        other = data_fg_import_at(i);
        lo = other < t->submit_fn ? other : t->submit_fn;
        hi = other < t->submit_fn ? t->submit_fn : other;
        for (k = 0; k < NAMES_N && known[k] != other; k++) {}
        if (!other || k < NAMES_N || other == t->submit_fn || hi - lo > 0x100000u ||
            proc_region_prot(t->pid, lo, (uint32_t)(hi - lo) + 1u, &prot) != 1)
            continue;
        line_add("%s%c0x%x", shown++ ? ", " : "other imports from the driver, counted from the submit function: ",
                 other < t->submit_fn ? '-' : '+', (unsigned)(hi - lo));
    }
    line_end();
    if (!P.fn_n)
        return;
    /* The table first: a stub jumps through it from its very first call. */
    memset(back, 0xa5, sizeof(back));
    ok = !proc_write(t->pid, buf + FG_SCRATCH_OFF, (const uint8_t *)table, sizeof(table)) &&
         !proc_read(t->pid, buf + FG_SCRATCH_OFF, (uint8_t *)back, sizeof(back)) &&
         !memcmp(table, back, sizeof(table));
    for (i = 0; ok && i < P.fn_n; i++)
        ok = data_fg_swap_import(t->pid, slot[i], table[i].fn, t->stubs + i * DATA_PROBE_STUB_LEN);
    logmsg(ok ? "OK" : "WARN", "fg_probe: %u of %u functions are counted", ok ? P.fn_n : i ? i - 1u : 0u, P.fn_n);
}

/* ---- one measurement ---- */

static void event(uint64_t t0, uint32_t look, enum what what, unsigned arg) {
    if (g_ev_n < EVENTS_MAX)
        g_ev[g_ev_n++] = (struct event){ (uint32_t)(now_us() - t0), look, (uint16_t)what, (uint16_t)arg };
}

/* mdbg says yes to memory it did not copy, so two different fills have to disappear. */
static int readable(uint32_t pid, uint64_t va) {
    uint8_t a[SAMPLE], b[SAMPLE];
    uint32_t prot = 0;
    unsigned i, same = 0;
    if (proc_region_prot(pid, va, SAMPLE, &prot) != 1 || (prot & 4u))
        return 0;
    memset(a, 0xa5, sizeof(a));
    memset(b, 0x5a, sizeof(b));
    if (proc_read(pid, va, a, SAMPLE) || proc_read(pid, va, b, SAMPLE))
        return 0;
    for (i = 0; i < SAMPLE; i++)
        same += a[i] == 0xa5u && b[i] == 0x5au;
    return same < SAMPLE;
}

/* A place left of the middle and two thirds down: road or ground, no UI. Textures are stored
 * in 64 KB blocks of 128 x 128 pixels. All spots start at a 16 KB page, see evict(). */
static void add_spot(uint32_t pid, uint64_t va, uint32_t w, uint32_t h, enum what what, unsigned arg) {
    struct spot *s = &g_spot[g_spot_n];
    uint32_t bw = (w + 127u) / 128u, bh = (h + 127u) / 128u;
    if (!plausible(va) || g_spot_n == sizeof(g_spot) / sizeof(g_spot[0]))
        return;
    va += ((uint64_t)(bh * 2u / 3u) * bw + bw / 3u) * 0x10000u + 0x4000u;
    if (!readable(pid, va)) {
        logmsg("INFO", "fg_probe: %s memory at 0x%llx cannot be read",
               what == DEPTH ? "depth" : what == MOTION ? "motion" : "picture", (unsigned long long)va);
        return;
    }
    memset(s, 0, sizeof(*s));
    s->va = va;
    s->what = (uint16_t)what;
    s->arg = (uint16_t)arg;
    proc_read(pid, va, s->last, SAMPLE);
    g_spot_n++;
}

/* Remembers every address the game's descriptors name for depth (0) and motion (1). */
static void note_texture(unsigned kind, const uint32_t *td) {
    uint64_t va = tex_va(td);
    unsigned i;
    if (!plausible(va))
        return;
    for (i = 0; i < P.tex_n[kind]; i++)
        if (P.tex[kind][i] == va)
            return;
    if (P.tex_n[kind] == TEX_MAX)
        return;
    P.tex[kind][P.tex_n[kind]++] = va;
    logmsg("INFO", "fg_probe: %s texture %u at 0x%llx, descriptor %08x %08x %08x %08x %08x %08x %08x %08x",
           kind ? "motion" : "depth", P.tex_n[kind], (unsigned long long)va, td[0], td[1], td[2], td[3], td[4],
           td[5], td[6], td[7]);
}

static void set_spots(const struct data_probe_target *t, const struct fg_rt_ctx *c, const struct scratch *s) {
    uint32_t w = (((s->vel[2] & 0xfffu) << 2) | (s->vel[1] >> 30)) + 1u, h = ((s->vel[2] >> 14) & 0x3fffu) + 1u;
    unsigned i;
    g_spot_n = 0;
    for (i = 0; i < P.tex_n[0]; i++)
        add_spot(t->pid, P.tex[0][i], w, h, DEPTH, i);
    for (i = 0; i < P.tex_n[1]; i++)
        add_spot(t->pid, P.tex[1][i], w, h, MOTION, i);
    for (i = 0; i < 2u; i++)
        add_spot(t->pid, c->swap_bufs[i], c->swap_w, c->swap_h, PICTURE, i);
}

/* Looks at the game for LOOK_US. Returns the number of looks, 0 when a read failed. */
static uint32_t watch_frames(const struct data_probe_target *t, uint64_t buf, uint64_t *took) {
    struct scratch was, is;
    struct fg_rt_ctx c0, c;
    uint8_t now[SAMPLE];
    uint64_t t0;
    uint32_t look = 0, eop, frame, label;
    unsigned i;

    g_ev_n = 0;
    if (!read_scratch(t, buf, &was) || proc_read(t->pid, t->ctx, (uint8_t *)&c0, sizeof(c0)))
        return 0;
    eop = was.sched.held_tail;
    t0 = now_us();
    while (now_us() - t0 < LOOK_US) {
        look++;
        evict(0, sizeof(is));
        if (!read_scratch(t, buf, &is) || proc_read(t->pid, t->ctx, (uint8_t *)&c, sizeof(c)))
            return 0;
        /* In the order they follow each other, for the case that one look sees several. */
        if (c.pending_seq != c0.pending_seq)
            event(t0, look, PASS, 0);
        if (is.fence != was.fence)
            event(t0, look, PASSED, 0);
        if (is.sched.fg_done_head != was.sched.fg_done_head)
            event(t0, look, RELEASE, 0);
        if (c.exec_count != c0.exec_count)
            event(t0, look, EXECUTE, 0);
        if (is.sched.held_tail != was.sched.held_tail)
            event(t0, look, FLIP, is.sched.held_tail - was.sched.held_tail);
        for (i = 0; i < P.fn_n; i++)
            if (is.fn[i].calls != was.fn[i].calls) {
                uint32_t n = is.fn[i].calls - was.fn[i].calls;
                event(t0, look, CALL, i | (n > 255u ? 255u : n) << 8);
            }
        if (is.sched.dcb_calls != was.sched.dcb_calls)
            event(t0, look, SUBMIT, is.sched.dcb_calls - was.sched.dcb_calls);
        note_texture(0, is.dep);
        note_texture(1, is.vel);
        for (i = 0; i < g_spot_n; i++) {
            struct spot *s = &g_spot[i];
            if (proc_read(t->pid, s->va, now, SAMPLE) || !memcmp(now, s->last, SAMPLE))
                continue;
            memcpy(s->last, now, SAMPLE);
            event(t0, look, (enum what)s->what, s->arg);
        }
        frame = eop & 3u;
        if (eop != is.sched.held_tail && is.sched.held_q[frame].ready && plausible(is.sched.held_q[frame].eop_va)) {
            evict((uint32_t)is.sched.held_q[frame].eop_va, 64u);
            if (!proc_read(t->pid, is.sched.held_q[frame].eop_va, (uint8_t *)&label, 4u) &&
                label >= is.sched.held_q[frame].eop_val) {
                event(t0, look, FINISHED, 0);
                eop++;
            }
        }
        was = is;
        c0 = c;
    }
    *took = now_us() - t0;
    return look;
}

/* ---- what the events say ---- */

struct span { uint32_t first, last; int seen; };
struct frame {
    struct span tex[3];         /* depth, motion, picture: changed before the frame was finished */
    uint32_t start, finished, pass, passed, release, end, finished_look;
    unsigned early[2];          /* depth, motion: changed after it, while the passes ran */
    int complete;
};

static void span_add(struct span *s, uint32_t us) {
    if (!s->seen)
        s->first = us;
    s->last = us;
    s->seen = 1;
}

/* Reads one frame, from its submit to the next. Returns the index of the next submit. */
static unsigned next_frame(unsigned i, struct frame *f) {
    memset(f, 0, sizeof(*f));
    while (i < g_ev_n && g_ev[i].what != SUBMIT)
        i++;
    if (i == g_ev_n)
        return i;
    f->start = g_ev[i++].us;
    for (; i < g_ev_n && g_ev[i].what != SUBMIT; i++) {
        const struct event *e = &g_ev[i];
        uint32_t us = e->us - f->start;
        if (e->what == FINISHED) {
            f->finished = us;
            f->finished_look = e->look;
        } else if (e->what == PASS) {
            f->pass = us;
        } else if (e->what == PASSED) {
            f->passed = us;
        } else if (e->what == RELEASE) {
            f->release = us;
        } else if (e->what >= DEPTH && e->what <= PICTURE) {
            /* The GPU may empty its caches when it finishes, so the look after still counts.
             * The end of our own passes empties them for sure: changes from there on say nothing. */
            if (!f->finished_look || e->look <= f->finished_look + 1u)
                span_add(&f->tex[e->what - DEPTH], us);
            else if (e->what != PICTURE && !f->passed)
                f->early[e->what - DEPTH]++;
        }
    }
    if (i < g_ev_n) {
        f->end = g_ev[i].us - f->start;
        f->complete = f->finished && f->pass && f->release;
    }
    return i;
}

/* 0 = all of a came before b, 1 = all of it after, 2 = mixed, 3 = not both seen */
static unsigned order(const struct span *a, const struct span *b) {
    if (!a->seen || !b->seen)
        return 3;
    return a->last <= b->first ? 0u : a->first >= b->last ? 1u : 2u;
}

static void show_events(unsigned from, unsigned to) {
    static const char *const names[] = { "SetFlip", "submit", "FINISHED", "passes", "passes done", "release",
                                         "Execute", "depth", "motion", "picture" };
    uint32_t t0 = g_ev[from].us;
    for (; from < to; from++) {
        const struct event *e = &g_ev[from];
        double ms = (double)(e->us - t0) / 1000.0;
        if (e->what == CALL)
            line_add("%.1f %s x%u | ", ms, P.fn_name[e->arg & 0xffu] + 6, e->arg >> 8);
        else if (e->what >= DEPTH)
            line_add("%.1f %s%u | ", ms, names[e->what], e->arg);
        else
            line_add("%.1f %s | ", ms, names[e->what]);
    }
    line_end();
}

static void report(uint32_t looks, uint64_t took) {
    static const char *const names[3] = { "depth", "motion", "picture" };
    unsigned ord[2][4], early[2] = { 0u, 0u }, seen[3] = { 0u, 0u, 0u }, frames = 0, shown = 0, i, k, at = 0;
    unsigned moved = 0, calls[DATA_PROBE_STUBS], waiting[DATA_PROBE_STUBS];
    uint64_t first[3] = { 0u, 0u, 0u }, last[3] = { 0u, 0u, 0u }, fin = 0, pass = 0, rel = 0, end = 0;
    int open = 0;
    struct frame f;

    memset(ord, 0, sizeof(ord));
    memset(calls, 0, sizeof(calls));
    memset(waiting, 0, sizeof(waiting));
    for (; (k = next_frame(at, &f)) < g_ev_n; at = k) {
        if (f.complete) {
            frames++;
            for (i = 0; i < 2u; i++) {
                ord[i][order(&f.tex[i], &f.tex[2])]++;
                early[i] += f.early[i] != 0u;
            }
            moved += f.tex[1].seen || f.early[1];
            for (i = 0; i < 3u; i++)
                if (f.tex[i].seen) {
                    seen[i]++;
                    first[i] += f.tex[i].first;
                    last[i] += f.tex[i].last;
                }
            fin += f.finished;
            pass += f.pass;
            rel += f.release;
            end += f.end;
        }
    }
    /* Calls to the other functions, and how many came while a frame waited for its passes. */
    for (i = 0; i < g_ev_n; i++) {
        if (g_ev[i].what == SUBMIT)
            open = 1;
        else if (g_ev[i].what == RELEASE)
            open = 0;
        else if (g_ev[i].what == CALL) {
            calls[g_ev[i].arg & 0xffu] += g_ev[i].arg >> 8;
            waiting[g_ev[i].arg & 0xffu] += open ? g_ev[i].arg >> 8 : 0u;
        }
    }
    P.runs++;
    P.moving += moved * 2u > frames;
    logmsg("INFO", "fg_probe: ---- %u: %u whole frames, one look every %u us%s", P.runs, frames,
           looks ? (unsigned)(took / looks) : 0u, moved * 2u > frames ? "" : ", camera still or no motion seen");
    if (!frames)
        return;
    for (i = 0; i < 2u; i++)
        logmsg("INFO", "fg_probe: %s written before the picture in %u frames, AFTER it in %u, mixed in %u, not seen in %u; "
               "changed while the passes ran in %u", names[i], ord[i][0], ord[i][1], ord[i][2], ord[i][3], early[i]);
    line_add("ms after submit: ");
    for (i = 0; i < 3u; i++)
        if (seen[i])
            line_add("%s %.1f-%.1f, ", names[i], (double)first[i] / seen[i] / 1000.0, (double)last[i] / seen[i] / 1000.0);
    line_add("finished %.1f, passes %.1f, release %.1f, next submit %.1f", (double)fin / frames / 1000.0,
             (double)pass / frames / 1000.0, (double)rel / frames / 1000.0, (double)end / frames / 1000.0);
    line_end();
    for (i = 0; i < P.fn_n; i++)
        line_add("%s%s %u calls, %u of them from submit to release", i ? "; " : "", P.fn_name[i], calls[i], waiting[i]);
    line_end();
    for (at = 0; shown < SHOWN_FRAMES && (k = next_frame(at, &f)) < g_ev_n; at = k) {
        while (g_ev[at].what != SUBMIT)
            at++;
        if (!f.complete || (!f.tex[0].seen && !f.tex[1].seen && !f.early[0] && !f.early[1]))
            continue;
        show_events(at, k);
        shown++;
    }
}

/* ---- what follows the flip in the same command buffer ---- */

struct walk { unsigned dwords, draws, dispatches, buffers, buffer_dwords, flushes, waits; const char *end; };

static void walk_packets(uint32_t pid, uint64_t va, uint64_t eop_va, uint32_t eop_val, struct walk *w) {
    static uint32_t win[WALK_WINDOW];
    unsigned at = 0, have = 0;
    memset(w, 0, sizeof(*w));
    for (;;) {
        const uint32_t *p;
        uint32_t head, op, len;
        if (w->dwords >= WALK_MAX) {
            w->end = "stopped, too long";
            return;
        }
        if (at + 8u > have) {   /* no packet needs more than its first 6 dwords here */
            uint32_t n = WALK_WINDOW;
            va += (uint64_t)at * 4u;
            at = have = 0;
            while (n >= 8u && proc_read(pid, va, (uint8_t *)win, n * 4u))
                n /= 2u;        /* the end of the mapping */
            if (n < 8u) {
                w->end = "not readable";
                return;
            }
            have = n;
        }
        p = win + at;
        head = p[0];
        if (head == 0x80000000u || head == 0xffff1000u) {
            len = 1u;
        } else if (head >> 30 != 3u) {
            w->end = "no packet";
            return;
        } else {
            len = ((head >> 16) & 0x3fffu) + 2u;
            op = (head >> 8) & 0xffu;
            if (op == 0x3fu) {
                uint64_t ib = (((uint64_t)(p[2] & 0xffffu) << 32) | p[1]) & ~3ull;
                if (p[3] & (1u << 20)) {        /* goes on somewhere else */
                    if (!plausible(ib)) {
                        w->end = "bad chain";
                        return;
                    }
                    w->dwords += len;
                    va = ib;
                    at = have = 0;
                    continue;
                }
                w->buffers++;
                w->buffer_dwords += p[3] & 0xfffffu;
            } else if (op == 0x49u && (p[3] & ~3u) == (uint32_t)eop_va && p[4] == (uint32_t)(eop_va >> 32) && p[5] == eop_val) {
                w->end = "frame end";
                return;
            }
            w->draws += op == 0x24u || op == 0x25u || op == 0x27u || op == 0x2cu || op == 0x2du || op == 0x35u || op == 0x38u;
            w->dispatches += op == 0x15u || op == 0x16u;
            w->flushes += op == 0x49u || op == 0x58u || op == 0x46u;
            w->waits += op == 0x3cu;
        }
        w->dwords += len;
        if (at + len > have) {
            va += (uint64_t)(at + len) * 4u;
            at = have = 0;
        } else {
            at += len;
        }
    }
}

static void look_behind_flip(const struct data_probe_target *t, uint64_t buf) {
    struct scratch s, after;
    struct walk w;
    uint64_t until = now_us() + 100000u;
    uint32_t calls, i;
    if (!read_scratch(t, buf, &s))
        return;
    /* Right after a submit: the commands are complete and stay for a while. */
    for (calls = s.sched.dcb_calls; s.sched.dcb_calls == calls || !s.sched.held_q[(s.sched.held_tail - 1u) & 3u].ready;)
        if (now_us() > until || !read_scratch(t, buf, &s))
            return;
    i = (s.sched.held_tail - 1u) & 3u;
    if (!plausible(s.sched.held_dcb[i]))
        return;
    walk_packets(t->pid, s.sched.held_dcb[i], s.sched.held_q[i].eop_va, s.sched.held_q[i].eop_val, &w);
    if (!read_scratch(t, buf, &after) || after.sched.held_tail - s.sched.held_tail > 1u)
        return; /* too slow: the game may have written over it */
    logmsg("INFO", "fg_probe: behind the flip in the same submit: %u dwords, %u draws, %u dispatches, %u nested buffers "
           "(%u dwords), %u flushes, %u waits; %s", w.dwords, w.draws, w.dispatches, w.buffers, w.buffer_dwords,
           w.flushes, w.waits, w.end);
}

/* ---- what the passes work on, as a file ---- */

struct part { uint64_t va; uint32_t kind, first_row, rows, row_bytes; }; /* rows of 64 KB blocks */
struct dump_head {
    char magic[8];
    uint32_t bytes, parts;
    struct part part[5];        /* depth, motion, both real pictures, the generated one */
    struct fg_rt_ctx ctx;
    struct scratch scratch;
};

/* The same strip of the screen in all of them: lines 768 to 1279 of 2160, around the horizon. */
static uint32_t dump_parts(uint32_t pid, const struct fg_rt_ctx *c, const struct scratch *s, struct part part[5]) {
    uint32_t w = (((s->vel[2] & 0xfffu) << 2) | (s->vel[1] >> 30)) + 1u, h = ((s->vel[2] >> 14) & 0x3fffu) + 1u;
    uint32_t i, sum = 0;
    if (w != 2560u || h != 1440u || c->swap_w != 3840u)
        return 0;
    part[0] = (struct part){ tex_va(s->dep), 0u, 4u, 3u, 20u * 0x10000u };
    part[1] = (struct part){ tex_va(s->vel), 1u, 4u, 3u, 20u * 0x10000u };
    part[2] = (struct part){ c->swap_bufs[0], 2u, 6u, 4u, 30u * 0x10000u };
    part[3] = (struct part){ c->swap_bufs[1], 3u, 6u, 4u, 30u * 0x10000u };
    part[4] = (struct part){ c->fg_buf_va, 4u, 6u, 4u, 30u * 0x10000u };
    for (i = 0; i < 5u; i++) {
        if (!plausible(part[i].va) || !readable(pid, part[i].va + part[i].first_row * part[i].row_bytes))
            return 0;
        sum += part[i].rows * part[i].row_bytes;
    }
    return sum;
}

/* Stops the game between the start of the passes and the release of the next frame. The GPU
 * finishes them meanwhile. 1 = stopped there, with *c and *s read afterwards. */
static int stop_in_passes(const struct data_probe_target *t, uint64_t buf, struct fg_rt_ctx *c, struct scratch *s) {
    uint64_t until = now_us() + 200000u;
    uint32_t seq;
    if (proc_read(t->pid, t->ctx, (uint8_t *)c, sizeof(*c)))
        return 0;
    for (seq = c->pending_seq; c->pending_seq == seq;)
        if (now_us() > until || proc_read(t->pid, t->ctx, (uint8_t *)c, sizeof(*c)))
            return 0;
    seq = c->pending_seq;
    if (proc_pause(t->pid, 1))
        return 0;
    usleep(10000);
    if (!proc_read(t->pid, t->ctx, (uint8_t *)c, sizeof(*c)) && read_scratch(t, buf, s) && c->pending_seq == seq &&
        s->sched.held_tail != s->sched.held_head && s->sched.fg_done_head == s->sched.held_head)
        return 1;
    proc_pause(t->pid, 0);
    return 0;
}

static void take_dump(const struct data_probe_target *t, uint64_t buf) {
    struct dump_head head;
    struct scratch s;
    uint64_t t0 = 0;
    uint32_t sum, at = 0, i, k, stopped = 0;
    uint8_t *data;
    char name[64];
    FILE *f;
    int ok = 0;

    memset(&head, 0, sizeof(head));
    if (proc_read(t->pid, t->ctx, (uint8_t *)&head.ctx, sizeof(head.ctx)) || !read_scratch(t, buf, &s) ||
        (sum = dump_parts(t->pid, &head.ctx, &s, head.part)) == 0u || (data = malloc(sum)) == NULL) {
        logmsg("WARN", "fg_probe: no picture data saved (size or memory)");
        P.dumps = DUMPS;
        return;
    }
    memset(data, 0xa5, sum); /* real memory now, not while the game stands still */
    for (i = 0; i < DUMP_TRIES && !ok; i++)
        ok = stop_in_passes(t, buf, &head.ctx, &head.scratch);
    if (ok) {
        t0 = now_us();
        for (i = 0; i < 5u; i++)
            for (k = 0; k < head.part[i].rows * head.part[i].row_bytes; k += DUMP_CHUNK, at += DUMP_CHUNK)
                ok &= !proc_read(t->pid, head.part[i].va + head.part[i].first_row * head.part[i].row_bytes + k,
                                 data + at, DUMP_CHUNK);
        proc_pause(t->pid, 0);
        stopped = (uint32_t)(now_us() - t0) / 1000u;
        memcpy(head.magic, "FGDUMP1", 8u);
        head.bytes = (uint32_t)sizeof(head);
        head.parts = 5u;
        snprintf(name, sizeof(name), DUMP_FILE, P.dumps + 1u);
        f = ok ? fopen(name, "wb") : NULL;
        ok = f && fwrite(&head, sizeof(head), 1u, f) == 1u && fwrite(data, 1u, sum, f) == sum;
        if (f && fclose(f))
            ok = 0;
        P.dumps++;
        logmsg(ok ? "OK" : "WARN", "fg_probe: picture data %u %s, %u MB, game stopped for %u ms", P.dumps,
               ok ? "saved" : "NOT saved", (unsigned)(sum >> 20), stopped);
    } else {
        logmsg("INFO", "fg_probe: could not stop the game at the right moment, tried again later");
    }
    free(data);
}

/* ---- the schedule ---- */

static int start(const struct data_probe_target *t, uint64_t buf) {
    FILE *f;
    if (access(DATA_PROBE_GUARD, F_OK) == 0) {
        logmsg("WARN", "fg_probe: the last measuring did not end well; off. To try again, delete %s", DATA_PROBE_GUARD);
        return 0;
    }
    if ((f = fopen(DATA_PROBE_GUARD, "w")) == NULL)
        return 0;
    fsync(fileno(f));
    fclose(f);
    P.guard = 1;
    g_evict = malloc(EVICT_PAGES * EVICT_PAGE);
    if (g_evict)
        memset((void *)(uintptr_t)g_evict, 1, EVICT_PAGES * EVICT_PAGE); /* real memory behind every page */
    logmsg("INFO", "fg_probe: measuring starts; the picture does not change");
    ps5_log_flush();
    find_functions(t, buf);
    ps5_log_flush();
    return 1;
}

static void drop_guard(void) {
    if (P.guard)
        remove(DATA_PROBE_GUARD);
    P.guard = 0;
}

static void over(void) {
    free((void *)(uintptr_t)g_evict);
    g_evict = NULL;
}

void data_probe_begin(void) {
    if (P.runs)
        drop_guard(); /* the game was closed, but measuring did work */
    over();
    memset(&P, 0, sizeof(P));
}

void data_probe_tick(const struct data_probe_target *t, unsigned long now) {
    struct fg_rt_ctx c;
    struct scratch s;
    uint64_t took = 0;
    uint32_t looks;
    unsigned moving = P.moving;

    if (P.state == 2)
        return;
    if (!P.next_ms)
        P.next_ms = now + FIRST_MS;
    if (now < P.next_ms)
        return;
    P.next_ms = now + EVERY_MS;
    memset(&c, 0, sizeof(c));
    if (proc_read(t->pid, t->ctx, (uint8_t *)&c, sizeof(c)) || !c.fg_buf_va || !read_scratch(t, c.fg_buf_va, &s))
        return;
    if (!P.state)
        P.state = start(t, c.fg_buf_va) ? 1 : 2;
    if (P.state == 2)
        return;
    note_texture(0, s.dep);
    note_texture(1, s.vel);
    set_spots(t, &c, &s);
    looks = watch_frames(t, c.fg_buf_va, &took);
    if (looks) {
        report(looks, took);
        look_behind_flip(t, c.fg_buf_va);
        if (P.moving > moving && P.dumps < DUMPS)
            take_dump(t, c.fg_buf_va);
    }
    if (P.runs >= PROVEN)
        drop_guard();
    if (P.moving >= ENOUGH || P.runs >= MOST) {
        P.state = 2;
        over();
        logmsg("OK", "fg_probe: MEASURING IS DONE (%u times, %u with a moving camera)", P.runs, P.moving);
    }
    ps5_log_flush();
}
