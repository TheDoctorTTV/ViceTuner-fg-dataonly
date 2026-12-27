/* data_probe.c -- see data_probe.h.
 *
 * The import slots of the graphics library's command functions are pointed at stubs for about a
 * third of a second. Each stub notes which function was called, from where, and where in which
 * command buffer the game stood, then goes on to the real function. Then the game is stopped
 * while the generator's passes run, and the command memory those calls went to is saved. */
#include "data_probe.h"
#include "data_fg.h"
#include "fg_runtime.h"
#include "fg_sched.h"
#include "proc_io.h"
#include "ps5_sys.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define FIRST_MS      20000u    /* after the first generated frame: loading is over */
#define EVERY_MS      30000u
#define RECORDINGS    3u
#define RECORD_US     300000u
#define STOP_TRIES    8u
#define CHUNK         0x4000u   /* one page, and more than mdbg was ever asked for at once */
#define PAGES_MAX     1400u     /* 22 MB */
#define HASH          4096u

/* The recording: free room behind the saved motion, see fg_runtime.h. */
#define RING_OFF      0x04e80000u
#define RING_CALLS    0x8000u
#define RING_TARGETS  0x40u
#define RING_FIRST    0x400u
struct call { uint32_t fn, thread; uint64_t dcb, from, cursor; };
_Static_assert(sizeof(struct call) == 32u, "the stubs count on it");
_Static_assert(RING_TARGETS + DATA_PROBE_FUNCS * 8u <= RING_FIRST, "targets");
_Static_assert(RING_OFF >= FG_BUF3_OFF + FG_SAVED_MOTION_OFF + 2560u * 1440u * 4u, "over the saved motion");
/* FG_BUF_BYTES of the data-only runtime */
_Static_assert(RING_OFF + RING_FIRST + RING_CALLS * 32u <= 0x05000000u, "beyond the buffer");

/* Everything in libSceAgc that writes commands, without its sceAgc. All take the buffer first. */
static const char *const NAMES[] = {
    "AcbAcquireMem", "AcbAtomicGds", "AcbAtomicMem", "AcbCondExec", "AcbCopyData",
    "AcbDispatchIndirect", "AcbDmaData", "AcbEventWrite", "AcbInitializeDefaultHardwareState",
    "AcbJump", "AcbMemSemaphore", "AcbPopMarker", "AcbPrimeUtcl2", "AcbPushMarker",
    "AcbResetQueue", "AcbRewind", "AcbSetFlip", "AcbSetMarker", "AcbSetWorkloadComplete",
    "AcbSetWorkloadStreamInactive", "AcbSetWorkloadsActive", "AcbWaitRegMem",
    "AcbWaitUntilSafeForRendering", "AcbWriteData", "CbBranch", "CbCondWrite", "CbDispatch",
    "CbMemSemaphore", "CbNop", "CbReleaseMem", "CbSetShRegisterRangeDirect",
    "CbSetShRegistersDirect", "CbSetUcRegisterRangeDirect", "CbSetUcRegistersDirect",
    "DcbAcquireMem", "DcbAtomicGds", "DcbAtomicMem", "DcbClearState", "DcbCondExec",
    "DcbContextStateOp", "DcbCopyData", "DcbDispatchIndirect", "DcbDmaData", "DcbDrawIndex",
    "DcbDrawIndexAuto", "DcbDrawIndexIndirect", "DcbDrawIndexIndirectMulti",
    "DcbDrawIndexMultiInstanced", "DcbDrawIndexOffset", "DcbDrawIndirect", "DcbDrawIndirectMulti",
    "DcbEventWrite", "DcbGetLodStats", "DcbJump", "DcbMemSemaphore", "DcbPopMarker",
    "DcbPrimeUtcl2", "DcbPushMarker", "DcbResetQueue", "DcbRewind", "DcbSetBaseIndirectArgs",
    "DcbSetCfRegisterDirect", "DcbSetCfRegisterRangeDirect", "DcbSetCxRegisterDirect",
    "DcbSetCxRegistersIndirect", "DcbSetIndexBuffer", "DcbSetIndexCount",
    "DcbSetIndexIndirectArgs", "DcbSetIndexSize", "DcbSetMarker", "DcbSetNumInstances",
    "DcbSetPredication", "DcbSetShRegisterDirect", "DcbSetShRegistersIndirect",
    "DcbSetUcRegisterDirect", "DcbSetUcRegistersIndirect", "DcbSetWorkloadComplete",
    "DcbSetWorkloadStreamInactive", "DcbSetWorkloadsActive", "DcbStallCommandBufferParser",
    "DcbWaitRegMem", "DcbWaitUntilSafeForRendering", "DcbWriteData"
};
#define NAMES_N (sizeof(NAMES) / sizeof(NAMES[0]))

struct file_head {
    char magic[8];
    uint32_t bytes, fns, pages, calls;      /* calls: ever counted, the ring holds the last ones */
    uint64_t base;
    struct fg_rt_ctx ctx;
    uint32_t td[16];                        /* the game's motion and depth */
    uint32_t fence[16];
    struct fg_pace_ctl sched;
    uint32_t slot_rva[DATA_PROBE_FUNCS];
    char name[DATA_PROBE_FUNCS][40];
    uint64_t page[PAGES_MAX];
};                                          /* then the ring's calls, then the pages */

static struct {
    int state;              /* 0 = not started, 1 = recording now and then, 2 = over */
    unsigned long next_ms;
    unsigned done, tries, n;
    struct data_fg_slot slot[DATA_PROBE_FUNCS];
    uint64_t target[DATA_PROBE_FUNCS];
    char name[DATA_PROBE_FUNCS][40];
} P;

static struct file_head g_head;
static uint16_t g_hash[HASH];

/* ---- the stubs ---- */

/* mov r10d, number; jmp common. Only r10, r11 and the flags change, which every call may
 * change anyway; rax and rcx are put back. */
void data_probe_make_stubs(uint8_t out[DATA_PROBE_CODE_LEN], uint64_t ctx_buf_va) {
    static const uint8_t common[] = {
        0x50,                                           /* push rax */
        0x51,                                           /* push rcx */
        0x49, 0xbb, 0, 0, 0, 0, 0, 0, 0, 0,             /* mov r11, &ctx->fg_buf_va */
        0x4d, 0x8b, 0x1b,                               /* mov r11, [r11] */
        0x49, 0x81, 0xc3, 0x00, 0x00, 0xe8, 0x04,       /* add r11, RING_OFF */
        0xb8, 0x01, 0x00, 0x00, 0x00,                   /* mov eax, 1 */
        0xf0, 0x41, 0x0f, 0xc1, 0x03,                   /* lock xadd [r11], eax */
        0x25, 0xff, 0x7f, 0x00, 0x00,                   /* and eax, RING_CALLS - 1 */
        0xc1, 0xe0, 0x05,                               /* shl eax, 5 */
        0x49, 0x8d, 0x84, 0x03, 0x00, 0x04, 0x00, 0x00, /* lea rax, [r11+rax+RING_FIRST] */
        0x44, 0x89, 0x10,                               /* mov [rax], r10d */
        0x64, 0x8b, 0x0c, 0x25, 0, 0, 0, 0,             /* mov ecx, fs:[0] */
        0x89, 0x48, 0x04,                               /* mov [rax+4], ecx */
        0x48, 0x89, 0x78, 0x08,                         /* mov [rax+8], rdi */
        0x48, 0x8b, 0x4c, 0x24, 0x10,                   /* mov rcx, [rsp+16]: the return address */
        0x48, 0x89, 0x48, 0x10,                         /* mov [rax+16], rcx */
        0x31, 0xc9,                                     /* xor ecx, ecx */
        0x48, 0x85, 0xff,                               /* test rdi, rdi */
        0x74, 0x03,                                     /* je +3 */
        0x48, 0x8b, 0x0f,                               /* mov rcx, [rdi]: where it writes next */
        0x48, 0x89, 0x48, 0x18,                         /* mov [rax+24], rcx */
        0x4f, 0x8b, 0x5c, 0xd3, 0x40,                   /* mov r11, [r11+r10*8+RING_TARGETS] */
        0x59, 0x58,                                     /* pop rcx; pop rax */
        0x41, 0xff, 0xe3                                /* jmp r11 */
    };
    uint32_t i;
    _Static_assert(sizeof(common) <= DATA_PROBE_COMMON, "common part");
    memset(out, 0xcc, DATA_PROBE_CODE_LEN);
    memcpy(out, common, sizeof(common));
    memcpy(out + 4, &ctx_buf_va, 8u);
    for (i = 0; i < DATA_PROBE_FUNCS; i++) {
        uint32_t at = DATA_PROBE_COMMON + i * DATA_PROBE_STUB_LEN;
        int32_t rel = -(int32_t)(at + 11u);
        memcpy(out + at, "\x41\xba", 2u);
        memcpy(out + at + 2u, &i, 4u);
        out[at + 6u] = 0xe9;
        memcpy(out + at + 7u, &rel, 4u);
    }
}

/* ---- small helpers ---- */

static uint64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000ull + (uint64_t)t.tv_nsec / 1000ull;
}

static int plausible(uint64_t va) { return va >> 20 && !(va >> 47); }

static int read_state(const struct data_probe_target *t, uint64_t buf) {
    return !proc_read(t->pid, t->ctx, (uint8_t *)&g_head.ctx, sizeof(g_head.ctx)) &&
           !proc_read(t->pid, buf + FG_SCRATCH_OFF + FG_VEL_TD_OFF, (uint8_t *)g_head.td,
                      sizeof(g_head.td) + sizeof(g_head.fence) + sizeof(g_head.sched));
}
_Static_assert(offsetof(struct file_head, fence) - offsetof(struct file_head, td) == FG_FENCE_OFF - FG_VEL_TD_OFF &&
               offsetof(struct file_head, sched) - offsetof(struct file_head, td) == FG_SCHED_OFF - FG_VEL_TD_OFF,
               "read_state() reads them in one go");

/* ---- which functions the game calls ---- */

static void add_function(const struct data_probe_target *t, uint64_t now, const char *name) {
    uint64_t at = data_fg_import_slot(t->base, now);
    if (!now || !at || P.n == DATA_PROBE_FUNCS)
        return;
    P.slot[P.n] = (struct data_fg_slot){ at, now, t->stubs + DATA_PROBE_COMMON + P.n * DATA_PROBE_STUB_LEN };
    P.target[P.n] = now;
    snprintf(P.name[P.n], sizeof(P.name[0]), "%s", name);
    P.n++;
}

static int find_functions(const struct data_probe_target *t) {
    unsigned i;
    char full[64];
    if (!data_fg_read_imports(t->pid, t->base))
        return 0;
    /* These two hold the runtime's own hooks: 0 is the submit, 1 the SetFlip. */
    add_function(t, t->submit, "SubmitDcb");
    add_function(t, t->set_flip, "DcbSetFlip");
    if (P.n != 2u)
        return 0;
    for (i = 0; i < NAMES_N; i++) {
        snprintf(full, sizeof(full), "sceAgc%s", NAMES[i]);
        add_function(t, proc_sym(t->pid, "libSceAgc", full), NAMES[i]);
    }
    logmsg("INFO", "fg_probe: GTA imports %u of %u command functions", P.n - 2u, (unsigned)NAMES_N);
    return 1;
}

static int swap(const struct data_probe_target *t, int in) {
    struct data_fg_slot h[DATA_PROBE_FUNCS];
    unsigned i;
    for (i = 0; i < P.n; i++)
        h[i] = in ? P.slot[i] : (struct data_fg_slot){ P.slot[i].slot, P.slot[i].to, P.slot[i].from };
    return data_fg_swap_imports(t->pid, h, P.n);
}

/* ---- one recording ---- */

/* Stops the game between the start of the generator's passes and the release of the next frame:
 * the last submitted commands are complete then and stay. 1 = stopped there. */
static int stop_in_passes(const struct data_probe_target *t, uint64_t buf) {
    uint64_t until = now_us() + 200000u;
    uint32_t seq;
    if (!read_state(t, buf))
        return 0;
    for (seq = g_head.ctx.pending_seq; g_head.ctx.pending_seq == seq;)
        if (now_us() > until || !read_state(t, buf))
            return 0;
    seq = g_head.ctx.pending_seq;
    if (proc_pause(t->pid, 1))
        return 0;
    if (read_state(t, buf) && g_head.ctx.pending_seq == seq && g_head.sched.held_tail != g_head.sched.held_head &&
        g_head.sched.fg_done_head == g_head.sched.held_head)
        return 1;
    proc_pause(t->pid, 0);
    return 0;
}

/* Reads the page of va once. The commands are written through the same mapping, plain memory. */
static void add_page(const struct data_probe_target *t, uint64_t va, uint8_t *pages) {
    uint32_t h, n = g_head.pages;
    va &= ~(uint64_t)(CHUNK - 1u);
    if (!plausible(va) || n == PAGES_MAX)
        return;
    for (h = (uint32_t)(va >> 14) % HASH; g_hash[h]; h = (h + 1u) % HASH)
        if (g_head.page[g_hash[h] - 1u] == va)
            return;
    if (!proc_is_rw_va(t->pid, va, CHUNK) || proc_read(t->pid, va, pages + (size_t)n * CHUNK, CHUNK))
        return;
    g_head.page[n] = va;
    g_hash[h] = (uint16_t)(n + 1u);
    g_head.pages = n + 1u;
}

/* Buffers that a saved page calls or goes on in: INDIRECT_BUFFER packets. */
static void add_called(const struct data_probe_target *t, uint32_t page, uint8_t *pages) {
    const uint32_t *d = (const uint32_t *)(const void *)(pages + (size_t)page * CHUNK);
    uint32_t i, k;
    for (i = 0; i + 4u <= CHUNK / 4u; i++) {
        uint32_t bytes = (d[i + 3u] & 0xfffffu) * 4u;
        uint64_t va = (((uint64_t)(d[i + 2u] & 0xffffu) << 32) | d[i + 1u]) & ~3ull;
        if (d[i] != 0xc0023f00u || !bytes)
            continue;
        for (k = 0; k < bytes + CHUNK; k += CHUNK)
            add_page(t, va + (k < bytes ? k : bytes - 4u), pages);
    }
}

static void count_calls(const struct call *c, uint32_t n) {
    uint32_t i, per[DATA_PROBE_FUNCS] = { 0u }, frames;
    char line[200] = "";
    size_t len = 0;
    for (i = 0; i < n; i++)
        if (c[i].fn < P.n)
            per[c[i].fn]++;
    frames = per[1] ? per[1] : 1u;
    for (i = 0; i < P.n; i++) {
        char one[64];
        snprintf(one, sizeof(one), "%s%s %.1f", len ? ", " : "", P.name[i], (double)per[i] / frames);
        if (len + strlen(one) >= sizeof(line)) {
            logmsg("INFO", "fg_probe: %s", line);
            len = 0;
            memmove(one, one + 2, strlen(one) - 1u);
        }
        snprintf(line + len, sizeof(line) - len, "%s", one);
        len = strlen(line);
    }
    logmsg("INFO", "fg_probe: %s (calls per SetFlip)", line);
}

static int save(const uint8_t *calls, const uint8_t *pages) {
    char name[64];
    FILE *f;
    int ok;
    memcpy(g_head.magic, "FGCMDS1", 8u);
    g_head.bytes = (uint32_t)sizeof(g_head);
    g_head.fns = P.n;
    snprintf(name, sizeof(name), DATA_PROBE_FILE, P.done + 1u);
    f = fopen(name, "wb");
    ok = f && fwrite(&g_head, sizeof(g_head), 1u, f) == 1u &&
         fwrite(calls, sizeof(struct call), RING_CALLS, f) == RING_CALLS &&
         fwrite(pages, CHUNK, g_head.pages, f) == g_head.pages;
    if (f && fclose(f))
        ok = 0;
    return ok;
}

/* Returns 0 when nothing more should be tried. */
static int record(const struct data_probe_target *t, uint64_t buf) {
    uint8_t head[RING_FIRST], back[RING_FIRST];
    uint8_t *calls = malloc(RING_CALLS * sizeof(struct call)), *pages = malloc((size_t)PAGES_MAX * CHUNK);
    const struct call *c = (const struct call *)(const void *)calls;
    uint64_t t0;
    uint32_t i, k, n = 0, ms = 0;
    int stopped = 0, ok = 0, out;

    memset(head, 0, sizeof(head));
    memcpy(head + RING_TARGETS, P.target, sizeof(P.target));
    memset(back, 0xa5, sizeof(back));
    if (!calls || !pages || proc_write(t->pid, buf + RING_OFF, head, sizeof(head)) ||
        proc_read(t->pid, buf + RING_OFF, back, sizeof(back)) || memcmp(head, back, sizeof(head))) {
        logmsg("WARN", "fg_probe: no room to record");
        free(calls);
        free(pages);
        return 0;
    }
    /* Real memory now, not while the game stands still. */
    memset(calls, 0xff, RING_CALLS * sizeof(struct call));
    memset(pages, 0, (size_t)PAGES_MAX * CHUNK);
    memset(&g_head, 0, sizeof(g_head));
    memset(g_hash, 0, sizeof(g_hash));
    g_head.base = t->base;
    memcpy(g_head.name, P.name, sizeof(g_head.name));
    for (i = 0; i < P.n; i++)
        g_head.slot_rva[i] = (uint32_t)(P.slot[i].slot - t->base);

    if (!swap(t, 1)) {
        logmsg("WARN", "fg_probe: the stubs could not be set");
        free(calls);
        free(pages);
        return 0;
    }
    usleep(RECORD_US);
    for (i = 0; i < STOP_TRIES && !stopped; i++)
        stopped = stop_in_passes(t, buf);
    if (stopped) {
        t0 = now_us();
        ok = !proc_read(t->pid, buf + RING_OFF, (uint8_t *)&g_head.calls, 4u);
        for (k = 0; k < RING_CALLS * sizeof(struct call); k += CHUNK)
            ok &= !proc_read(t->pid, buf + RING_OFF + RING_FIRST + k, calls + k, CHUNK);
        n = g_head.calls < RING_CALLS ? g_head.calls : RING_CALLS;
        /* The newest first, in case there are too many. */
        for (i = 0; ok && i < n; i++) {
            uint64_t at = c[(g_head.calls - 1u - i) & (RING_CALLS - 1u)].cursor;
            add_page(t, at, pages);
            add_page(t, at + 0x1000u, pages);
        }
        for (i = 0; ok && i < g_head.pages; i++)
            add_called(t, i, pages);
        proc_pause(t->pid, 0);
        ms = (uint32_t)(now_us() - t0) / 1000u;
    }
    out = swap(t, 0) || swap(t, 0);
    if (!out)
        logmsg("WARN", "fg_probe: the stubs could not be taken out; they stay until the game restarts");
    if (!stopped) {
        logmsg("INFO", "fg_probe: could not stop the game at the right moment");
    } else {
        ok = ok && n && save(calls, pages);
        count_calls(c, n);
        logmsg(ok ? "OK" : "WARN", "fg_probe: recording %u %s: %u calls, %u pages, game stopped for %u ms",
               P.done + 1u, ok ? "saved" : "NOT saved", g_head.calls, g_head.pages, ms);
        P.done += ok != 0;
    }
    free(calls);
    free(pages);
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
    if (proc_read(t->pid, t->ctx, (uint8_t *)&c, sizeof(c)) || !c.fg_buf_va)
        return;
    if (!P.state) {
        P.state = 2;
        if (access(DATA_PROBE_GUARD, F_OK) == 0) {
            logmsg("WARN", "fg_probe: the last recording did not end well; off. To try again, delete %s", DATA_PROBE_GUARD);
            return;
        }
        if (!find_functions(t)) {
            logmsg("WARN", "fg_probe: the import slots were not found; nothing is recorded");
            return;
        }
        P.state = 1;
    }
    if (!guard_on()) {
        P.state = 2;
        return;
    }
    logmsg("INFO", "fg_probe: recording ...");
    ps5_log_flush(); /* if the game or console dies now, the log says where */
    go_on = record(t, c.fg_buf_va);
    if (go_on)
        remove(DATA_PROBE_GUARD);
    if (!go_on || P.done == RECORDINGS || ++P.tries == RECORDINGS * 3u) {
        P.state = 2;
        logmsg("OK", "fg_probe: RECORDING IS DONE (%u files)", P.done);
    }
    ps5_log_flush();
}
