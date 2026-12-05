// SPDX-License-Identifier: GPL-3.0-only
// The helper's lifecycle and recovery, with a fake transport for the borrowed process (no
// ptrace, no console) and a real loopback socket to a fake core. Ported from the PoC's
// tests/record_lifecycle.c: same fake calls, the file writers replaced by the socket.
#define CAPTURE_NO_MAIN 1
#define CAPTURE_QUIET 1
#define CAP_DIR "."
#define CONN_FILE "./helper-test.conn"
#define LOCK_PATH "./helper-test.lock"
#define LOG_PATH "./helper-test.log"
#define LOG_PREV_PATH "./helper-test.prev.log"
#define OPEN_RETRIES 3u
#define OPEN_RETRY_US 1000u
#define START_TRIES 2u
#define START_RETRY_US 1000u
#define NO_PICTURE_MS 1200u
#define MODE_WAIT_MS 700u
#define MODE_POLL_MS 2u
#define MODE_PAUSE_POLL_US 10000u
#define PAUSE_HEARTBEAT_MS 5000u
#define RECOVERY_ZERO_PAUSE_MS 12000u
#define START_WAIT_MS 600u
#define WATCHDOG_SOFT_MS 50u
#define WATCHDOG_HARD_MS 100u
#define TERM_GRACE_MS 50u
#define RECOVERY_POLL_US 10000u
#include <stdatomic.h>
#include <stdint.h>
#include <time.h>
#include <sys/ioctl.h>
#include <stdarg.h>
#include <errno.h>

static _Atomic uint64_t test_clock_offset_ms;
static int fail_nonblock_ioctl;
static int test_ioctl(int fd, unsigned long request, ...)
{
    va_list ap;
    va_start(ap, request);
    void *argument = va_arg(ap, void *);
    va_end(ap);
    if (fail_nonblock_ioctl) { errno = ENOTTY; return -1; }
    return ioctl(fd, request, argument);
}
static int test_clock_gettime(clockid_t clk, struct timespec *t)
{
    int r = clock_gettime(clk, t);
    if (!r && clk == CLOCK_MONOTONIC) {
        uint64_t off = atomic_load(&test_clock_offset_ms);
        uint64_t ns = (uint64_t)t->tv_nsec + (off % 1000u) * 1000000ull;
        t->tv_sec += (time_t)(off / 1000u + ns / 1000000000ull);
        t->tv_nsec = (long)(ns % 1000000000ull);
    }
    return r;
}

#define clock_gettime test_clock_gettime
#define ioctl test_ioctl
#include "../src/helper.c"
#undef clock_gettime
#undef ioctl
#undef main
#include <assert.h>

enum scenario { OK, VIDEO_OPEN_FAIL, VIDEO_START_FAIL, BAD_HEADERS, VIDEO_OVERSIZE, TRANSPORT_FAIL, CALLBACK_FAIL,
                NO_IDR, MODE_120HZ, MODE_120HZ_STOP, CLOSE_FAIL, MODE_TRANSITION, MODE_CHANGED, MODE_CHANGED_ZERO_PAUSE, CORE_CLOSES, BAD_PROFILE,
                HANDLE_READ_FAIL, STOP_SETUP, EOF_SETUP, STOP_HEADERS, SLOW_SETUP, MODE_OTHER, MODE_ZERO, STOP_ATTACH, EOF_ATTACH, STOP_MODE, EOF_MODE, MODE_QUERY_ONCE, MODE_QUERY_FAIL, RESTORED_ABORT,
                CHANGE_STATE_FAIL, ENABLE_SCAN_FAIL, READ_NOTHING_START, CLEANUP_MODE_QUERY_FAIL,
                SCENARIO_COUNT, READ_NOTHING_ONCE,
                RECOVER_OK, RECOVER_ZERO_MODE, RECOVER_REOPEN_FAIL, RECOVER_SECOND_FAULT, RECOVER_BAD_CLEANUP,
                RECOVER_TRANSPORT, RECOVER_UNKNOWN_ERROR, RECOVER_120HZ, RECOVER_EARLY_MODE, RECOVER_NOTHING,
                RECOVER_NOTHING_ALWAYS, RECOVER_WINDOW_ELAPSED, RECOVER_WINDOW_EXHAUSTED,
                RECOVER_LAST = RECOVER_WINDOW_EXHAUSTED };
static enum scenario scenario;
static int optional_exports, adaptive_case, start_retry;
static unsigned trace[256], trace_count;
static int force_read_pause;
static uint32_t forced_pause_mode;
static uint8_t scratch[0x4000], video_mem[FRAME_CAP];
static const uint64_t video_handle = 0x1234567800000012ull;
static unsigned calls[FUNCTION_COUNT], vstop, vclose, detached, freed, attachments, mode_samples, reads_in_session, mode_calls_in_session;
static uint64_t pause_zero_since;
static unsigned pause_trans_samples;
static int saw_video_start, saw_bitrate, error_fired, arbitrator_running;
static unsigned arbitrator_starts, arbitrator_stops;
static unsigned stop_write_failures, stop_writes;
static int64_t stop_result;
static const uint8_t real_sps[] = {
    0x67,0x4d,0x40,0x28,0x91,0x8a,0x01,0x40,0x16,0xec,0x05,0xa8,0x08,0x08,
    0x0a,0x00,0x00,0x1f,0x48,0x00,0x07,0x53,0x01,0x13,0x43,0xc7,0xc5,0x40
};
static struct start_req profile;
static _Atomic int fake_core_fd = -1; // set by main after the helper thread starts, read by it (TSan, R0-5)
static int end_holds, end_attempts;
static unsigned end_delay_us;
static int end_report_fd = -1;
static void send_simple(int fd, uint8_t type);

int sl_inject_begin(const char *name, sl_inject *ctx)
{
    assert(!strcmp(name, "SceRemotePlay"));
    memset(ctx, 0, sizeof *ctx);
    ctx->attached = 1; ctx->target_pid = 123;
    attachments++; reads_in_session = 0; mode_calls_in_session = 0; saw_video_start = saw_bitrate = 0;
    if (attachments == 2 && scenario != RECOVER_ZERO_MODE) { pause_zero_since = now_ms(); pause_trans_samples = 0; }
    ctx->scratch = (intptr_t)scratch; ctx->scratch_len = sizeof scratch;
    memcpy(ctx->scratch_backup, scratch, sizeof scratch); ctx->scratch_saved = 1;
    if (scenario == STOP_ATTACH) send_simple(fake_core_fd, CAP_STOP);
    if (scenario == EOF_ATTACH) shutdown(fake_core_fd, SHUT_WR);
    return 0;
}
int sl_inject_end(sl_inject *ctx)
{
    if (!ctx->attached) return 0;
    end_attempts++;
    if (end_delay_us) usleep(end_delay_us);
    if (end_report_fd >= 0) assert(write(end_report_fd, "R", 1) == 1);
    if (end_holds > 0) { end_holds--; return SL_END_HELD; }
    // Mirror inject.c: restore only journaled ranges marked in scratch_owned.
    for (size_t i = 0; i < sizeof scratch; i++)
        if (ctx->scratch_owned[i / 8] & (1u << (i % 8))) scratch[i] = ctx->scratch_backup[i];
    ctx->attached = 0; detached++; return 0;
}
int sl_inject_safe_to_exit(const sl_inject *ctx) { return !ctx->attached; }
intptr_t sl_resolve_in(pid_t pid, const char *module, const char *name)
{
    assert(pid == 123 && module);
    for (unsigned i = 0; i < FUNCTION_COUNT; i++)
        if (!strcmp(name, symbols[i])) return i + 1;
    assert(0); return 0;
}
intptr_t sl_resolve_nid_in(pid_t pid, const char *module, const char *nid)
{
    assert(pid == 123 && !strcmp(module, "libSceAvcap2.sprx"));
    const char *nids[] = {"RW88AiwmL+Y", "yN0w4tWivqs", "j7ClJpPRVQI"};
    for (unsigned i = 0; i < 3; i++) if (!strcmp(nid, nids[i])) return optional_exports ? AVCAP2_STATUS + i + 1 : 0;
    assert(0); return 0;
}
int sl_inject_read_at(sl_inject *ctx, intptr_t address, void *out, size_t n)
{
    assert(ctx->attached && !ctx->running);
    if ((uintptr_t)address >= (uintptr_t)scratch && (uintptr_t)address < (uintptr_t)scratch + sizeof scratch)
        assert((uintptr_t)address + n <= (uintptr_t)scratch + sizeof scratch);
    else assert(address == (intptr_t)video_mem && n <= sizeof video_mem);
    if (scenario == HANDLE_READ_FAIL && address == (intptr_t)scratch && n == 8) return -1;
    memcpy(out, (void *)address, n); return 0;
}
int sl_inject_ensure_stopped(sl_inject *ctx) { return ctx->attached && !ctx->running ? 0 : -1; }
int sl_inject_read_code_at(sl_inject *ctx, intptr_t address, void *out, size_t n)
{ return sl_inject_read_at(ctx, address, out, n); }
int sl_inject_write_at(sl_inject *ctx, intptr_t address, const void *input, size_t n)
{
    assert(ctx->attached && !ctx->running);
    assert((uintptr_t)address >= (uintptr_t)scratch && (uintptr_t)address + n <= (uintptr_t)scratch + sizeof scratch);
    if (n == 5 && !memcmp(input, "STOP", 5)) {
        ++stop_writes;
        if (stop_write_failures) { --stop_write_failures; return -1; }
    }
    size_t begin = (size_t)((uintptr_t)address - (uintptr_t)scratch);
    for (size_t i = begin; i < begin + n; i++) ctx->scratch_owned[i / 8] |= (uint8_t)(1u << (i % 8));
    memcpy((void *)address, input, n); return 0;
}

static int recovery_scenario(void) { return scenario >= RECOVER_OK; }

int64_t inj_call_fast(sl_inject *ctx, intptr_t fn, const uint64_t a[6], int save_fp)
{
    assert(ctx->attached && !ctx->quarantined && save_fp == 1);
    unsigned id = (unsigned)fn - 1;
    assert(id < FUNCTION_COUNT);
    calls[id]++;
    if (trace_count < sizeof trace / sizeof *trace) trace[trace_count++] = id;
    switch (id) {
    case MODE:
        if (force_read_pause && error_fired) {
            *(uint32_t *)(uintptr_t)a[0] = forced_pause_mode;
            break;
        }
        mode_calls_in_session++;
        // R7-6: teardown's output-mode read is diagnostic, after the encoder closes.
        if (scenario == CLEANUP_MODE_QUERY_FAIL && vclose)
            return -1;
        if (calls[READ_VIDEO] && !vstop && (scenario == MODE_QUERY_FAIL || (scenario == MODE_QUERY_ONCE && !error_fired))) {
            error_fired = 1; return -1;
        }
        if (calls[MODE] == 2 && scenario == STOP_MODE) send_simple(fake_core_fd, CAP_STOP);
        if (calls[MODE] == 2 && scenario == EOF_MODE) shutdown(fake_core_fd, SHUT_WR);
        if (scenario == MODE_TRANSITION) *(uint32_t *)(uintptr_t)a[0] = mode_calls_in_session <= 6 ? 0 : 0x30;
        else if (scenario == MODE_120HZ) *(uint32_t *)(uintptr_t)a[0] = mode_calls_in_session <= 6 ? 0x40 : 0x30;
        else if (scenario == MODE_120HZ_STOP) *(uint32_t *)(uintptr_t)a[0] = 0x40;
        else if (scenario == MODE_CHANGED && attachments > 1)
            *(uint32_t *)(uintptr_t)a[0] = mode_calls_in_session <= 6 ? 0x40 : 0x30;
        else if (scenario == MODE_CHANGED_ZERO_PAUSE && attachments > 1) {
            // Transitional mode 0 longer than both MODE_WAIT_MS and START_WAIT_MS, then jitter, then 0x30.
            if (now_ms() - pause_zero_since < MODE_WAIT_MS + 150) {
                *(uint32_t *)(uintptr_t)a[0] = 0;
            } else {
                pause_trans_samples++;
                *(uint32_t *)(uintptr_t)a[0] = pause_trans_samples == 1 ? 0x31 :
                                               pause_trans_samples == 2 ? 0 :
                                               pause_trans_samples == 3 ? 0x40 : 0x30;
            }
        }
        else if (scenario == RECOVER_EARLY_MODE && attachments == 1 && reads_in_session && !error_fired) *(uint32_t *)(uintptr_t)a[0] = 0;
        else if (scenario == RECOVER_ZERO_MODE && error_fired) {
            // Console regression: 12 s of mode 0 after ReadVideo 0x81950009, with one
            // stray 0x13c halfway through. No 0x40 sample occurs anywhere in this case.
            uint64_t elapsed = now_ms() - pause_zero_since;
            if (elapsed < RECOVERY_ZERO_PAUSE_MS) {
                uint32_t sample = 0;
                if (elapsed >= RECOVERY_ZERO_PAUSE_MS / 2 && !pause_trans_samples) {
                    sample = 0x13c;
                    pause_trans_samples++;
                }
                *(uint32_t *)(uintptr_t)a[0] = sample;
            } else {
                mode_samples++;
                *(uint32_t *)(uintptr_t)a[0] = 0x13c;
            }
        }
        else if (recovery_scenario() && error_fired && attachments == 1) {
            mode_samples++;
            *(uint32_t *)(uintptr_t)a[0] = scenario == RECOVER_120HZ ? 0x40 : 0x13c;
        } else if (scenario == RECOVER_120HZ && attachments > 1)
            *(uint32_t *)(uintptr_t)a[0] = mode_calls_in_session <= 6 ? 0x40 : 0x13c;
        else if (recovery_scenario() && attachments > 1) *(uint32_t *)(uintptr_t)a[0] = 0x13c;
        else *(uint32_t *)(uintptr_t)a[0] = calls[READ_VIDEO] > 0 ?
            (scenario == MODE_CHANGED || scenario == MODE_CHANGED_ZERO_PAUSE) ? 0x40 : scenario == MODE_OTHER ? 0x31 : scenario == MODE_ZERO && attachments == 1 ? 0 : 0x30 : 0x30;
        break;
    case SET_CALLBACK:
        assert(a[0] == FEATURE && a[1] == REMOTE_GETPID + 1);
        if (scenario == CALLBACK_FAIL) return -1;
        break;
    case CHANGE_STATE:
        assert(a[0] == FEATURE);
        if (!strcmp((const char *)(uintptr_t)a[1], "RUNNING")) {
            assert(!arbitrator_running);
            if (scenario == CHANGE_STATE_FAIL) return -1;
            arbitrator_running = 1; arbitrator_starts++;
        } else {
            assert(!strcmp((const char *)(uintptr_t)a[1], "STOP") && arbitrator_running);
            assert(!calls[OPEN_VIDEO] || vclose == calls[OPEN_VIDEO] || scenario == VIDEO_OPEN_FAIL ||
                   scenario == HANDLE_READ_FAIL || scenario == RECOVER_REOPEN_FAIL);
            arbitrator_running = 0; arbitrator_stops++;
            return stop_result;
        }
        break;
    case CLEAR_CALLBACK: assert(!arbitrator_running); break;
    case ENABLE_SCAN: if (scenario == ENABLE_SCAN_FAIL) return -1; break;
    case AVCAP2_STATUS: break;
    case AVCAP2_QUERY:
        if (adaptive_case == 4) return -1;
        memset((void *)(uintptr_t)a[1], 0x11, 0x20);
        memset((void *)(uintptr_t)a[2], 0x22, 0x20); break;
    case AVCAP2_STREAM_BUFFER:
        *(uint64_t *)(uintptr_t)a[1] = (uintptr_t)video_mem;
        *(uint64_t *)(uintptr_t)a[2] = adaptive_case == 5 ? STREAM_BUFFER_MAX + 1ull : sizeof video_mem;
        break;
    case REMOTE_MEMSET:
        assert(a[0] == (uintptr_t)video_mem && a[1] == 0x80 && a[2] == sizeof video_mem);
        memset(video_mem, 0x80, sizeof video_mem); return a[0];
    case OPEN_VIDEO:
        if (adaptive_case) {
            unsigned size = le32(scratch + 8);
            if (adaptive_case == 11 && calls[OPEN_VIDEO] <= 2) return (int32_t)OPEN_BUSY;
            if (adaptive_case == 2 || ((adaptive_case == 1 || adaptive_case == 4) && size == 0x2e0)) return (int32_t)OPEN_BUSY;
            if (adaptive_case == 6 || (adaptive_case == 8 && size == 0x2e8) ||
                (adaptive_case == 9 && size == 0x2e0)) return -1;
            if (size == 0x2e8) {
                assert(!le32(scratch + 0x238) && !le32(scratch + 0x23c));
                assert(le32(scratch + 0xdc) == 0x23);
                assert(le32(scratch + 0x1b8) == (adaptive_case == 4 ? 0u : 0x11111111u));
            }
            *(uint64_t *)(uintptr_t)a[0] = video_handle; break;
        }
        if (scenario == RECOVER_ZERO_MODE && attachments > 1) {
            // Neither the stray sample nor a partial stable run may reopen the encoder.
            assert(now_ms() - pause_zero_since >= RECOVERY_ZERO_PAUSE_MS);
            assert(pause_trans_samples == 1 && mode_samples >= 3);
        }
        assert(a[0] == (uint64_t)(uintptr_t)scratch && a[1] == a[0] + 8 && a[2] == 0);
        assert(*(uint32_t *)(scratch + 8) == 0x2e0);
        assert(*(uint32_t *)(scratch + 0x20) == profile.selector);
        assert(*(uint32_t *)(scratch + 0x24) == profile.fps_flag);
        assert(*(uint32_t *)(scratch + 0x2c) == 0);
        assert(*(uint32_t *)(scratch + 0xd0) == profile.bitrate && *(uint32_t *)(scratch + 0xd4) == profile.bitrate);
        assert(*(uint32_t *)(scratch + 0x210) == profile.width && *(uint32_t *)(scratch + 0x214) == profile.height);
        assert(*(uint32_t *)(scratch + 0x2a8) != 0x40u); // never capture in 120 Hz mode
        assert(*(uint32_t *)(scratch + 0x2a8) == (recovery_scenario() && attachments > 1 ? 0x13cu : 0x30u));
        if (scenario == RECOVER_REOPEN_FAIL && attachments > 1) return -1;
        if (scenario == VIDEO_OPEN_FAIL) return -1;
        *(uint64_t *)(uintptr_t)a[0] = video_handle; break;
    case BITRATE_SET:
        assert(a[0] == video_handle && !saw_video_start);   // before Start, never after
        assert(*(uint32_t *)(scratch + 0x780 + 8) == profile.bitrate);
        saw_bitrate = 1; break;
    case START:
        if (scenario == STOP_SETUP) send_simple(fake_core_fd, CAP_STOP);
        if (scenario == EOF_SETUP) shutdown(fake_core_fd, SHUT_WR);
        if (scenario == SLOW_SETUP) usleep(START_WAIT_MS * 1000 + 10000);
        assert(a[0] == video_handle && (saw_bitrate || adaptive_case));
        if (start_retry == 2 && calls[START] == 1) return (int64_t)(int32_t)START_NO_STREAMBUF;
        if (start_retry && calls[START] == 1) return -1;
        saw_video_start = 1;
        if (scenario == VIDEO_START_FAIL) return -1;
        break;
    case STOP: assert(a[0] == video_handle); vstop++; break;
    case CLOSE:
        assert(a[0] == video_handle); vclose++;
        if (scenario == CLOSE_FAIL || scenario == RECOVER_BAD_CLEANUP) return -1;
        break;
    case HEADERS: {
        assert(a[0] == video_handle && saw_video_start);
        if (scenario == STOP_HEADERS) { send_simple(fake_core_fd, CAP_STOP); return 0; }
        uint8_t *p = (void *)(uintptr_t)a[1];
        put32(p, 0x10, scenario == BAD_HEADERS ? 129 : sizeof real_sps); put32(p, 0x98, 2);
        memcpy(p + 0x18, real_sps, sizeof real_sps); p[0xa0] = 0x68; p[0xa1] = 0xee;
        break;
    }
    case KEYFRAME: assert(a[0] == video_handle); break;
    case READ_VIDEO:
        assert(a[0] == video_handle && a[1] == (uint64_t)(uintptr_t)video_mem && a[2] == FRAME_CAP &&
               a[3] == (uint64_t)(uintptr_t)(scratch + READ_META_OFF) && a[4] == 0);
        // Simulate sceAvcap2ReadVideo writing output metadata into SceRemotePlay's scratch page.
        memset((void *)(uintptr_t)a[3], 0x55, READ_META_LEN);
        usleep(1000);
        reads_in_session++;
        if (force_read_pause) { error_fired = 1; return (int64_t)(int32_t)0x81950009u; }
        if (scenario == RESTORED_ABORT) { ctx->quarantined = ctx->aborted_restored = 1; return SL_CALL_ERROR; }
        if (scenario == TRANSPORT_FAIL) { ctx->quarantined = 1; return SL_CALL_ERROR; }
        if (scenario == READ_NOTHING_START || (scenario == READ_NOTHING_ONCE && reads_in_session == 3)) return (int64_t)(int32_t)0x81950002u;
        if ((scenario == RECOVER_NOTHING || scenario == RECOVER_NOTHING_ALWAYS) &&
            (attachments == 1 || scenario == RECOVER_NOTHING_ALWAYS) && reads_in_session >= 3) {
            error_fired = 1;
            return (int64_t)(int32_t)0x81950002u;
        }
        if (recovery_scenario() && scenario != RECOVER_NOTHING && scenario != RECOVER_NOTHING_ALWAYS &&
            attachments == 1 && reads_in_session == 3) {
            error_fired = 1;
            if (scenario == RECOVER_ZERO_MODE) pause_zero_since = now_ms();
            if (scenario == RECOVER_TRANSPORT) { ctx->quarantined = 1; return SL_CALL_ERROR; }
            if (scenario == RECOVER_UNKNOWN_ERROR) return (int64_t)(int32_t)0x81950001u;
            return (int64_t)(int32_t)0x81950009u;
        }
        // R7-12: advance the monotonic clock deterministically inside live reads so session 5
        // starts with all 4 reopens in the rolling minute, then ages the oldest reopen out.
        if ((scenario == RECOVER_WINDOW_ELAPSED || scenario == RECOVER_WINDOW_EXHAUSTED) && reads_in_session == 2) {
            if (attachments == 2 || attachments == 3)
                atomic_fetch_add(&test_clock_offset_ms, (uint64_t)RECOVERY_WINDOW_MS / 3u);
            else if (attachments == RECOVERY_MAX + 1)
                atomic_fetch_add(&test_clock_offset_ms, (uint64_t)RECOVERY_WINDOW_MS / 3u + 5000u);
        }
        if (scenario == RECOVER_SECOND_FAULT && attachments > 1 && reads_in_session == 3)
            return (int64_t)(int32_t)0x81950009u;
        if (scenario == RECOVER_WINDOW_ELAPSED && attachments > 1 && attachments <= RECOVERY_MAX + 1 && reads_in_session == 3)
            return (int64_t)(int32_t)0x81950009u;
        if (scenario == RECOVER_WINDOW_EXHAUSTED && attachments > 1 && reads_in_session == 3)
            return (int64_t)(int32_t)0x81950009u;
        if (scenario == VIDEO_OVERSIZE) return FRAME_CAP + 1;
        // an IDR, or (second read on) a P slice, as Annex-B access units
        if (scenario == NO_IDR || (reads_in_session % 2 == 0 && scenario != OK)) memcpy(video_mem, "\0\0\0\1\x41\x80", 6);
        else memcpy(video_mem, "\0\0\0\1\x65\x80", 6);
        return 6;
    case REMOTE_MALLOC: return (intptr_t)video_mem;
    case REMOTE_FREE: assert(a[0] == (uint64_t)(uintptr_t)video_mem); freed++; return (int64_t)0xffffffffu;
    default: break;
    }
    return 0;
}

int64_t sl_inject_cleanup_call(sl_inject *ctx, intptr_t fn, const uint64_t args[6])
{
    int q = ctx->quarantined; ctx->quarantined = 0;
    int64_t rc = inj_call_fast(ctx, fn, args, 1);
    ctx->quarantined |= q; return rc;
}

// ---- the fake core -------------------------------------------------------------------------

static const uint8_t token[CAP_TOKEN_BYTES] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0xfe};
struct seen {
    unsigned videos, keys, headers, profiles, states[8], paused_states;
    int last_state, hello;
    char error[128];
    uint8_t headers_bytes[64];
    size_t headers_len;
    uint32_t profile_w, profile_h, profile_fps, profile_mode;
    unsigned frames_after_recovering;
};

static int read_exact(int fd, void *p, size_t n, int timeout_ms)
{
    uint8_t *b = p;
    while (n) {
        struct pollfd pf = {.fd = fd, .events = POLLIN};
        int r = poll(&pf, 1, timeout_ms);
        if (r == 0) return 0;
        if (r < 0) return -1;
        ssize_t got = recv(fd, b, n, 0);
        if (got <= 0) return -1;
        b += got; n -= (size_t)got;
    }
    return 1;
}

static void send_start(int fd, const struct start_req *r)
{
    uint8_t m[CAP_HEADER_BYTES + 24];
    cap_pack_header(m, CAP_START, 0, 24);
    cap_put32(m + 8, r->selector); cap_put32(m + 12, r->fps_flag); cap_put32(m + 16, r->bitrate);
    cap_put32(m + 20, r->width); cap_put32(m + 24, r->height); cap_put32(m + 28, r->fps);
    assert(send(fd, m, sizeof m, 0) == (ssize_t)sizeof m);
}

static void send_simple(int fd, uint8_t type)
{
    uint8_t m[CAP_HEADER_BYTES];
    cap_pack_header(m, type, 0, 0);
    assert(send(fd, m, sizeof m, 0) == (ssize_t)sizeof m);
}

static void *helper_thread(void *arg) { (void)arg; return (void *)(intptr_t)helper_run(); }

static int run_helper(const struct start_req *req, struct seen *s, int *rc_out, int write_conn, int send_start_msg)
{
    memset(s, 0, sizeof *s);
    int listener = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = {.sin_family = AF_INET};
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(listener, (struct sockaddr *)&a, sizeof a) == 0 && listen(listener, 2) == 0);
    socklen_t al = sizeof a;
    assert(getsockname(listener, (struct sockaddr *)&a, &al) == 0);
    if (write_conn) {
        FILE *f = fopen(CONN_FILE, "w");
        fprintf(f, "%u ", ntohs(a.sin_port));
        for (unsigned i = 0; i < CAP_TOKEN_BYTES; i++) fprintf(f, "%02x", token[i]);
        fprintf(f, "\n");
        fclose(f);
    } else unlink(CONN_FILE);
    net_fd = -1; net_dead = stop_requested = key_requested = 0; inbox_len = 0; quit = 0;
    pthread_t t;
    pthread_create(&t, NULL, helper_thread, NULL);
    int fd = -1;
    struct pollfd pf = {.fd = listener, .events = POLLIN};
    if (poll(&pf, 1, 2000) > 0) fd = accept(listener, NULL, NULL);
    int stopped = 0, keyed = 0;
    if (fd >= 0) {
        uint8_t h[CAP_HEADER_BYTES];
        static uint8_t buf[0x10000];
        int r = read_exact(fd, h, sizeof h, 2000);
        cap_header hh;
        if (r == 1 && !cap_parse_header(h, &hh) && hh.type == CAP_HELLO && hh.len == 4 + CAP_TOKEN_BYTES) {
            assert(read_exact(fd, buf, hh.len, 1000) == 1);
            s->hello = cap_get32(buf) == CAP_VERSION && !memcmp(buf + 4, token, CAP_TOKEN_BYTES);
        }
        fake_core_fd = fd;
        if (send_start_msg) send_start(fd, req);
        unsigned want_videos = (scenario == RECOVER_OK || scenario == RECOVER_ZERO_MODE || scenario == RECOVER_NOTHING || scenario == RECOVER_120HZ || scenario == MODE_CHANGED || scenario == MODE_CHANGED_ZERO_PAUSE || scenario == MODE_ZERO) ? 6 :
                               (scenario == RECOVER_WINDOW_ELAPSED) ? (RECOVERY_MAX + 2u) * 2u + 1u :
                               (scenario == RECOVER_SECOND_FAULT || scenario == RECOVER_NOTHING_ALWAYS || scenario == RECOVER_WINDOW_EXHAUSTED || scenario == RECOVER_UNKNOWN_ERROR) ? 1000 : 8; // fault ends it
        for (;;) {
            // An idle pause sends a heartbeat every 5 s; wait long enough to receive it.
            r = read_exact(fd, h, sizeof h, PAUSE_HEARTBEAT_MS + 1000);
            if (r <= 0) break;
            assert(!cap_parse_header(h, &hh));
            assert(hh.len < sizeof buf);
            if (hh.len) assert(read_exact(fd, buf, hh.len, 1000) == 1);
            switch (hh.type) {
            case CAP_VIDEO:
                s->videos++;
                if (hh.flags & CAP_KEY) s->keys++;
                assert(hh.len == 6 && !memcmp(buf, "\0\0\0\1", 4));
                if (s->last_state == CAP_RECOVERING || s->headers > 1) s->frames_after_recovering++;
                break;
            case CAP_HEADERS:
                s->headers++;
                s->headers_len = hh.len;
                memcpy(s->headers_bytes, buf, hh.len < sizeof s->headers_bytes ? hh.len : sizeof s->headers_bytes);
                break;
            case CAP_PROFILE:
                assert(hh.len == 16);
                s->profiles++;
                s->profile_w = cap_get32(buf); s->profile_h = cap_get32(buf + 4);
                s->profile_fps = cap_get32(buf + 8); s->profile_mode = cap_get32(buf + 12);
                break;
            case CAP_STATE:
                assert(hh.len >= 1 && buf[0] >= 1 && buf[0] <= 4);
                s->last_state = buf[0];
                s->states[buf[0]]++;
                if (buf[0] == CAP_RECOVERING && (hh.flags & CAP_PAUSED)) s->paused_states++;
                if (buf[0] == CAP_ERROR) { memcpy(s->error, buf + 1, hh.len - 1); s->error[hh.len - 1] = 0; }
                if (scenario == MODE_120HZ_STOP && buf[0] == CAP_RECOVERING && !stopped) {
                    stopped = 1;
                    send_simple(fd, CAP_STOP);
                }
                break;
            default: assert(0);
            }
            if (s->videos >= 2 && !keyed) { send_simple(fd, CAP_KEYFRAME); keyed = 1; }
            const int need_post_recover = scenario == RECOVER_OK || scenario == RECOVER_ZERO_MODE || scenario == RECOVER_NOTHING || scenario == RECOVER_120HZ || scenario == MODE_CHANGED || scenario == MODE_CHANGED_ZERO_PAUSE || scenario == MODE_ZERO;
            if (!stopped && s->videos >= want_videos && (!need_post_recover || s->frames_after_recovering >= 3) &&
                s->last_state == CAP_LIVE) {
                stopped = 1;
                if (scenario == CORE_CLOSES) { close(fd); fd = -1; break; }
                send_simple(fd, CAP_STOP);
            }
        }
        if (fd >= 0) close(fd);
    }
    close(listener);
    void *res = NULL;
    pthread_join(t, &res);
    *rc_out = (int)(intptr_t)res;
    assert(arbitrator_stops == arbitrator_starts - (unsigned)(scenario == TRANSPORT_FAIL || scenario == RECOVER_TRANSPORT));
    return 0;
}

static void reset_fake(void)
{
    force_read_pause = optional_exports = adaptive_case = start_retry = 0;
    v1_fill = 0;
    trace_count = 0; winner = (struct avcap_cache){0};
    unlink(ABI_CACHE_PATH); unlink(ABI_CACHE_PATH ".tmp");
    atomic_store(&test_clock_offset_ms, 0);
    memset(scratch, 0xab, sizeof scratch);
    memset(calls, 0, sizeof calls);
    vstop = vclose = detached = freed = attachments = mode_samples = reads_in_session = mode_calls_in_session = 0;
    pause_zero_since = 0; pause_trans_samples = 0;
    saw_video_start = saw_bitrate = error_fired = arbitrator_running = 0;
    arbitrator_starts = arbitrator_stops = 0;
}

static const struct start_req profiles[] = {
    {3, 0, 10000000, 1280, 720, 30}, {3, 1, 10000000, 1280, 720, 60},
    {4, 0, 15000000, 1920, 1080, 30}, {4, 1, 15000000, 1920, 1080, 60},
};

static int supervisor_cases(void)
{
    for (int phase = 0; phase < 4; phase++) {
        assert(!sl_broker_open(&supervisor));
        end_holds = end_attempts = 0;
        if (phase != 0) {
            memset(&supervisor.context, 0, sizeof supervisor.context);
            supervisor.context.attached = 1;
            memcpy(supervisor.context.scratch_backup, scratch, sizeof scratch);
            end_holds = phase == 3 ? RESTORE_MAX_ATTEMPTS - 1 : 0;
        }
        progress = mmap(NULL, sizeof *progress, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
        assert(progress != MAP_FAILED);
        memset(progress, 0, sizeof *progress); atomic_init(&progress->heartbeat_ms, now_ms());
        log_file = fopen(LOG_PATH, "w"); assert(log_file);
        int lock_fd = open(LOCK_PATH, O_CREAT | O_RDWR, 0600); assert(lock_fd >= 0);
        pid_t child = fork(); assert(child >= 0);
        if (!child) {
            sl_broker_worker(&supervisor);
            signal(SIGTERM, SIG_IGN);
            if (phase == 0 || phase == 3) _exit(phase == 3);
            if (phase == 2) {
                sl_inject view = {0};
                (void)sl_broker_request(&view, (enum sl_rpc_op)999, 0, NULL, 0, NULL, 0, NULL);
                _exit(1);
            }
            for (;;) pause(); // stopped by the real supervisor watchdog
        }
        sl_broker_parent(&supervisor); quit = 0;
        struct supervision request = {child, lock_fd};
        int result = (int)(intptr_t)supervise(&request);
        assert(result == (phase == 0 ? 0 : 1));
        assert(!supervisor.context.attached && !progress && !supervisor.shared);
        assert(end_attempts == (phase == 0 ? 0 : phase == 3 ? (int)RESTORE_MAX_ATTEMPTS : 1));
        int status; assert(waitpid(child, &status, WNOHANG) == -1 && errno == ECHILD);
        log_file = NULL;
    }
    // Permanent restoration failure must exit the entire tracer, not return a thread
    // result or retry forever. A pipe exposes each attempt and closes on process exit.
    int report[2]; assert(!pipe(report));
    uint64_t started = now_ms();
    pid_t tracer = fork(); assert(tracer >= 0);
    if (!tracer) {
        close(report[0]); end_report_fd = report[1];
        assert(!sl_broker_open(&supervisor));
        supervisor.context.attached = 1;
        supervisor.context.target_pid = 123;
        supervisor.context.stage = "end-stop-failed";
        end_holds = RESTORE_MAX_ATTEMPTS + 1;
        progress = mmap(NULL, sizeof *progress, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
        assert(progress != MAP_FAILED);
        memset(progress, 0, sizeof *progress); atomic_init(&progress->heartbeat_ms, now_ms());
        log_file = fopen(LOG_PATH, "w"); assert(log_file);
        int lock_fd = open(LOCK_PATH, O_CREAT | O_RDWR, 0600); assert(lock_fd >= 0);
        pid_t child = fork(); assert(child >= 0);
        if (!child) { sl_broker_worker(&supervisor); _exit(0); }
        sl_broker_parent(&supervisor); quit = 0;
        struct supervision request = {child, lock_fd};
        (void)supervise(&request);
        _exit(99); // exhaustion must terminate inside supervise()
    }
    close(report[1]);
    unsigned attempts = 0;
    for (;;) {
        struct pollfd p = {.fd = report[0], .events = POLLIN};
        assert(poll(&p, 1, 3000) > 0); // an unbounded retention loop must fail this test
        char marker;
        ssize_t n = read(report[0], &marker, 1);
        if (!n) break;
        assert(n == 1 && marker == 'R' && ++attempts <= RESTORE_MAX_ATTEMPTS);
    }
    close(report[0]);
    int status; assert(waitpid(tracer, &status, 0) == tracer);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 1);
    assert(attempts == RESTORE_MAX_ATTEMPTS);
    assert(now_ms() - started >= (RESTORE_MAX_ATTEMPTS - 1) * RECOVERY_POLL_US / 1000);
    FILE *log = fopen(LOG_PATH, "r"); assert(log);
    char lines[4096] = {0}; assert(fread(lines, 1, sizeof lines - 1, log) > 0); fclose(log);
    for (unsigned i = 1; i < RESTORE_MAX_ATTEMPTS; i++) {
        char expect[64];
        snprintf(expect, sizeof expect, "retaining tracer and retrying (%u/%u)", i, RESTORE_MAX_ATTEMPTS);
        assert(strstr(lines, expect));
    }
    char final_line[96];
    snprintf(final_line, sizeof final_line, "after %u attempts; supervisor exiting to release target=123", RESTORE_MAX_ATTEMPTS);
    assert(strstr(lines, final_line));
    return 5;
}

static int always_cancelled(void) { return 1; }
static unsigned cancel_checks;
static int cancel_after_publish(void) { return ++cancel_checks > 1; }

static void broker_cancelled_handle(void)
{
    sl_broker b;assert(!sl_broker_open(&b));
    b.context.attached = 1;
    b.context.scratch = (intptr_t)scratch;
    memcpy(scratch, &video_handle, sizeof video_handle); // OpenVideo succeeded in supervisor
    pid_t child = fork();assert(child >= 0);
    if (!child) {
        sl_broker_worker(&b);sl_broker_set_cancel(always_cancelled);
        struct capture c = {0};c.ctx.attached = 1;c.ctx.scratch = (intptr_t)scratch;
        c.fn[CLOSE] = CLOSE + 1;
        uint64_t handle = 0;
        assert(sl_broker_request(&c.ctx, SL_RPC_READ, (intptr_t)scratch, &handle, 8, NULL, 0, NULL) == SL_CALL_ERROR);
        assert(errno == ECANCELED);
        assert(!take_handle(&c, (intptr_t)scratch) && c.video_open && c.video == video_handle);
        vclose = 0;
        cleanup(&c);
        assert(vclose == 1 && !c.cleanup_failed && !c.video_unknown);
        _exit(0);
    }
    sl_broker_parent(&b);
    assert(!sl_broker_poll(&b, 1000));
    int status;assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    assert(!sl_broker_recover(&b) && !sl_broker_close(&b));
}

static void broker_deadline_cases(void)
{
    for (int phase = 0; phase < 4; phase++) {
        int cancel = phase == 1;
        sl_broker b;
        assert(!sl_broker_open(&b));
        b.timeout_ms = 30;
        if (phase >= 2) {
            b.context.attached = 1;
            end_holds = phase == 2;
            end_delay_us = phase == 2 ? 60000 : 10000;
            if (phase == 3) b.timeout_ms = 1000;
        }
        pid_t child = fork(); assert(child >= 0);
        if (!child) {
            sl_broker_worker(&b);
            if (cancel) sl_broker_set_cancel(always_cancelled);
            if (phase == 3) { cancel_checks = 0; sl_broker_set_cancel(cancel_after_publish); }
            sl_inject view = {0};
            uint64_t start = now_ms();
            int64_t result = sl_broker_request(&view, SL_RPC_END, 0, NULL, 0, NULL, 0, NULL);
            if (phase == 3) {
                assert(!result && cancel_checks > 1 && !view.attached && !view.quarantined && !b.failed);
            } else {
                assert(result == SL_CALL_ERROR && errno == (cancel ? ECANCELED : ETIMEDOUT));
                assert(view.quarantined == !cancel && b.failed == !cancel && now_ms() - start < 1000);
            }
            unsigned sequence = b.sequence;
            assert(sl_broker_request(&view, SL_RPC_END, 0, NULL, 0, NULL, 0, NULL) == SL_CALL_ERROR);
            assert(b.sequence == sequence);
            _exit(0);
        }
        sl_broker_parent(&b);
        if (phase >= 2) {
            assert(sl_broker_poll(&b, 1000) == (phase == 2 ? -1 : 0));
            assert(b.context.attached == (phase == 2));
        }
        int status; assert(waitpid(child, &status, 0) == child);
        assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        end_delay_us = 0;
        assert(!sl_broker_recover(&b) && !sl_broker_close(&b));
    }
}

static void log_cases(void)
{
    fclose(log_file); log_file = NULL;
    unlink(LOG_PATH);
    assert(!symlink("log-victim", LOG_PATH));
    log_line("must not follow symlink");
    assert(access("log-victim", F_OK) == -1);
    unlink(LOG_PATH);
    log_file = log_open(); assert(log_file);
    assert(!ftruncate(fileno(log_file), LOG_LIMIT - 10));
    pid_t child = fork(); assert(child >= 0);
    if (!child) { log_line("worker after rotation"); _exit(0); }
    int status; assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    log_line("parent after rotation");
    struct stat st;
    assert(!stat(LOG_PATH, &st) && st.st_size <= LOG_LIMIT);
    assert(!stat(LOG_PREV_PATH, &st) && st.st_size == LOG_LIMIT - 10);
    FILE *file = fopen(LOG_PATH, "r"); assert(file);
    char lines[2048] = {0}; assert(fread(lines, 1, sizeof lines - 1, file)); fclose(file);
    assert(strstr(lines, "worker after rotation") && strstr(lines, "parent after rotation"));
}

static void command_cases(void)
{
    const uint8_t types[] = {CAP_START, CAP_STOP, CAP_KEYFRAME};
    for (unsigned i = 0; i < sizeof types; i++) {
        for (int flags = 0; flags < 2; flags++) {
            int pair[2]; assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
            net_fd = pair[0]; net_dead = stop_requested = key_requested = 0; inbox_len = 0;
            uint8_t message[CAP_HEADER_BYTES + 24] = {0};
            uint32_t len = flags ? (i ? 0 : 24) : 1;
            cap_pack_header(message, types[i], flags ? CAP_KEY : 0, len);
            assert(send(pair[1], message, CAP_HEADER_BYTES + len, 0) == (ssize_t)(CAP_HEADER_BYTES + len));
            struct start_req request; int got = 0;
            net_poll(&request, &got, 100);
            assert(net_dead && !stop_requested && !key_requested && !got);
            close(pair[0]); close(pair[1]); net_fd = -1;
        }
    }
    net_dead = 0;
    int fd = socket(AF_INET, SOCK_STREAM, 0); assert(fd >= 0);
    struct sockaddr_in address = {.sin_family = AF_INET};
    assert(connect_core(fd, (struct sockaddr *)&address, sizeof address, now_ms()) == -1 && errno == ETIMEDOUT);
    quit = 1;
    assert(connect_core(fd, (struct sockaddr *)&address, sizeof address, now_ms() + 100) == -1 && errno == ECANCELED);
    quit = 0; close(fd);
    for (fail_nonblock_ioctl = 0; fail_nonblock_ioctl < 2; fail_nonblock_ioctl++) {
        int listener = socket(AF_INET, SOCK_STREAM, 0); assert(listener >= 0);
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        assert(!bind(listener, (struct sockaddr *)&address, sizeof address) && !listen(listener, 1));
        socklen_t len = sizeof address;
        assert(!getsockname(listener, (struct sockaddr *)&address, &len));
        fd = socket(AF_INET, SOCK_STREAM, 0); assert(fd >= 0);
        assert(!connect_core(fd, (struct sockaddr *)&address, sizeof address, now_ms() + 1000));
        int peer = accept(listener, NULL, NULL); assert(peer >= 0);
        close(peer); close(fd); close(listener);
        address.sin_port = 0;
    }
    fail_nonblock_ioctl = 0;
}

static void first_read_pause_cases(void)
{
    for (int exhausted = 0; exhausted < 2; exhausted++) {
        for (int mode = 0; mode < 2; mode++) {
            scenario = OK; reset_fake(); profile = profiles[0];
            force_read_pause = 1; forced_pause_mode = mode ? 0x40 : 0;
            struct recovery_window window = {0};
            if (exhausted) for (int i = 0; i < RECOVERY_MAX; i++) recovery_record(&window, now_ms());
            int pair[2]; assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
            net_fd = pair[0]; net_dead = stop_requested = key_requested = quit = 0; inbox_len = 0;
            assert(capture_session(&profile, &window, 0) == SESS_PAUSED);
            assert(!segment.frames && segment.paused_display && vstop == 1 && vclose == 1 && detached == 1);
            close(pair[0]); close(pair[1]); net_fd = -1;
        }
    }
    force_read_pause = 0;
}

static void adaptive_cases(void)
{
    for (int test = 0; test < 13; test++) {
        scenario = OK; reset_fake(); profile = profiles[0];
        optional_exports = test != 0 && test != 6;
        adaptive_case = test == 0 || test == 10 || test == 12 ? 0 : test == 2 ? 2 : test == 4 ? 4 : test == 5 ? 5 : test == 6 ? 6 : test == 8 ? 8 : test == 9 ? 9 : test == 11 ? 11 : 1;
        start_retry = test == 7 ? 1 : test == 12 ? 2 : 0;
        if (test == 3 || test == 4 || test == 5 || test == 7 || test == 8) winner.abi = ABI_V2_BUFS;
        net_fd = -1; net_dead = stop_requested = quit = 0;
        struct capture c = {.startup_deadline = now_ms() + 3000};
        assert(!sl_inject_begin("SceRemotePlay", &c.ctx));
        assert(!bind_functions(&c));
        assert(good(REMOTE(&c, INITIALIZE))); c.initialized = 1;
        uint32_t mode = 0x30;
        int64_t rc = open_adaptive(&c, c.ctx.scratch, &mode, &profile);
        if (test == 2) {
            assert((uint32_t)rc == OPEN_BUSY && calls[OPEN_VIDEO] == 2 + OPEN_RETRIES);
            // Primary exhausted its retries before the single V2 attempt.
            assert(c.abi == ABI_V2_BUFS && calls[AVCAP2_QUERY] == 1);
        } else if (test == 6) {
            assert(!good(rc) && calls[OPEN_VIDEO] == 1 && !calls[AVCAP2_QUERY]);
        } else {
            assert(good(rc));
            assert(c.abi == (test == 0 || test == 8 || test == 10 || test == 11 || test == 12 ? ABI_V1 : test == 4 ? ABI_V2_PLAIN : ABI_V2_BUFS));
            if (test == 0 || test == 10) {
                assert(trace_count == 3 && trace[0] == INITIALIZE && trace[1] == ENABLE_SCAN && trace[2] == OPEN_VIDEO);
            }
            if (test == 1) {
                unsigned stop = 0, init = 0, second = 0;
                for (unsigned i = 0; i < trace_count; i++) {
                    if (trace[i] == TERMINATE) stop = i;
                    if (trace[i] == INITIALIZE) init = i;
                    if (trace[i] == OPEN_VIDEO) second = i;
                }
                assert(stop > 2 && init == stop + 1 && second > init);
                unsigned opens = 0;
                for (unsigned i = 0; i < stop; i++) opens += trace[i] == OPEN_VIDEO;
                assert(opens == 1 + OPEN_RETRIES && calls[OPEN_VIDEO] == 2 + OPEN_RETRIES);
                assert(calls[TERMINATE] == 1 && calls[INITIALIZE] == 2);
            }
            if (test == 11) {
                assert(calls[OPEN_VIDEO] == 3 && calls[MODE] == 2);
                assert(!calls[AVCAP2_STATUS] && !calls[AVCAP2_QUERY]);
                assert(!calls[TERMINATE] && calls[INITIALIZE] == 1 && calls[ENABLE_SCAN] == 1);
            }
            if (test == 9) assert(calls[OPEN_VIDEO] == 2); // non-busy primary skips retries
            if (test == 3) assert(trace[1] == AVCAP2_STATUS && calls[ENABLE_SCAN] == 0 && calls[OPEN_VIDEO] == 1);
            assert(!take_handle(&c, c.ctx.scratch));
            assert(!start_adaptive(&c, c.ctx.scratch, &mode, &profile));
            assert(calls[AVCAP2_STREAM_BUFFER] == (test == 0 || test == 8 || test == 10 || test == 11 ? 0u : test == 7 ? 2u : 1u));
            assert(calls[REMOTE_MEMSET] == (test == 0 || test == 5 || test == 8 || test == 10 || test == 11 ? 0u : test == 7 ? 2u : 1u));
            assert(calls[BITRATE_SET] == (test == 0 || test == 7 || test == 8 || test == 10 || test == 11 ? 1u : test == 12 ? 2u : 0u));
            // v1 opened but Start wanted the 13.60 stream-buffer fill: one reopen + fill, then remembered.
            if (test == 12) assert(calls[START] == 2 && calls[OPEN_VIDEO] == 2 && vclose == 1 && v1_fill);
            else assert(!v1_fill);
            if (test == 0 || test == 10) {
                const unsigned expected[] = {INITIALIZE, ENABLE_SCAN, OPEN_VIDEO, BITRATE_SET, START};
                assert(trace_count == sizeof expected / sizeof *expected && !memcmp(trace, expected, sizeof expected));
            }
            if (test == 8) assert(calls[OPEN_VIDEO] == 2 && calls[TERMINATE] == 1);
            enum avcap_abi selected = c.abi;
            cache_load(); assert(winner.abi == (unsigned)selected);
            // A different SDK discards the hint, leaving ordinary probing available.
            firmware_sdk++; cache_load(); assert(winner.abi == ABI_NONE);
        }
        assert(!sl_inject_end(&c.ctx));
    }
    // SDK equality includes unknown firmware: only zero matches zero.
    const uint32_t sdks[] = {0, 0x13000000u, 0x13600007u};
    struct capture cached = {.abi = ABI_V2_BUFS};
    for (unsigned stored = 0; stored < sizeof sdks / sizeof *sdks; stored++) {
        firmware_sdk = sdks[stored]; cache_save(&cached, 0);
        for (unsigned current = 0; current < sizeof sdks / sizeof *sdks; current++) {
            firmware_sdk = sdks[current]; cache_load();
            assert(winner.abi == (stored == current ? ABI_V2_BUFS : ABI_NONE));
        }
    }
    firmware_sdk = 0;
    reset_fake();
}

int main(void)
{
    char dir[] = "/tmp/capture-helper-XXXXXX";
    assert(mkdtemp(dir) && !chdir(dir));
    log_file = fopen(LOG_PATH, "w");
    adaptive_cases();
    assert(watchdog_state(0) == 0 && watchdog_state(WATCHDOG_SOFT_MS - 1) == 0);
    assert(watchdog_state(WATCHDOG_SOFT_MS) == 1 && watchdog_state(WATCHDOG_HARD_MS - 1) == 1 && watchdog_state(WATCHDOG_HARD_MS) == 2);
    // no total duration: a run of any length with progress never trips
    assert(watchdog_state(1) == 0);
    assert(idle_ms(1001, 1000) == 0 && watchdog_state(idle_ms(1001, 1000)) == 0);
    assert(idle_ms(1000, 1000) == 0);
    assert(idle_ms(1000, 1000 + WATCHDOG_SOFT_MS) == WATCHDOG_SOFT_MS);
    assert(idle_ms(1000, 1000 + WATCHDOG_HARD_MS) == WATCHDOG_HARD_MS);
    // R7-12: rolling 4-reopens-per-minute window boundaries and oldest-slot replacement.
    {
        struct recovery_window w = {0};
        assert(recovery_allowed(&w, 0) && recovery_recent(&w, 0) == 0);
        assert(recovery_record(&w, 0) == 1);
        assert(recovery_recent(&w, RECOVERY_WINDOW_MS - 1u) == 1);
        assert(recovery_recent(&w, RECOVERY_WINDOW_MS) == 0);
        w = (struct recovery_window){0};
        assert(recovery_record(&w, 100) == 1);
        assert(recovery_record(&w, 200) == 2);
        assert(recovery_record(&w, 300) == 3);
        assert(recovery_record(&w, 400) == 4);
        assert(!recovery_allowed(&w, 100 + RECOVERY_WINDOW_MS - 1u));
        assert(!recovery_allowed(&w, 50)); // never underflow on a backward clock sample
        assert(recovery_allowed(&w, 100 + RECOVERY_WINDOW_MS));
        assert(recovery_recent(&w, 100 + RECOVERY_WINDOW_MS) == 3);
        assert(recovery_record(&w, 100 + RECOVERY_WINDOW_MS) == 4);
        assert(!recovery_allowed(&w, 200 + RECOVERY_WINDOW_MS - 1u));
        assert(recovery_allowed(&w, 200 + RECOVERY_WINDOW_MS));
    }
    // R7-5: one retry, retain pending STOP on unsent cleanup; API result stays log-only.
    for (unsigned failures = 0; failures <= 2; failures++) {
        struct capture c = {0};
        assert(!sl_inject_begin("SceRemotePlay", &c.ctx));
        for (unsigned i = 0; i < FUNCTION_COUNT; i++) c.fn[i] = i + 1;
        c.arbitrator_running = arbitrator_running = 1;
        stop_write_failures = failures; stop_writes = 0; stop_result = -1;
        unsigned before = arbitrator_stops;
        cleanup(&c);
        assert(stop_writes == (failures ? 2u : 1u));
        assert(c.arbitrator_running == (failures == 2));
        assert(c.cleanup_failed == (failures == 2));
        assert(arbitrator_stops == before + (failures < 2));
        arbitrator_running = 0;
    }
    stop_result = 0;
    log_cases();
    command_cases();
    broker_cancelled_handle();
    broker_deadline_cases();
    first_read_pause_cases();
    int cases = 0;

    // Every profile: the selector/fps flag/bitrate/size/rate budget reach the encoder, the bitrate
    // is set once before Start, headers and profile arrive before the first IDR, keyframe request
    // round trip, clean stop by the core's CAP_STOP.
    for (unsigned p = 0; p < 4; p++) {
        scenario = OK; profile = profiles[p];
        reset_fake();
        struct seen s; int rc;
        run_helper(&profile, &s, &rc, 1, 1);
        assert(s.hello && rc == 0);
        assert(s.profiles == 1 && s.profile_w == profile.width && s.profile_h == profile.height &&
               s.profile_fps == profile.fps && s.profile_mode == 0x30);
        uint8_t expected[128] = {0,0,0,1};
        memcpy(expected + 4, real_sps, sizeof real_sps);
        memcpy(expected + 4 + sizeof real_sps, "\0\0\0\1\x68\xee", 6);
        size_t expected_len = 10 + sizeof real_sps;
        assert(!capture_h264_timing(expected, &expected_len, sizeof expected, profile.fps));
        assert(s.headers == 1 && s.headers_len == expected_len && !memcmp(s.headers_bytes, expected, expected_len));
        assert(s.states[CAP_STARTING] == 1 && s.states[CAP_LIVE] == 1 && !s.states[CAP_ERROR] && !s.states[CAP_RECOVERING]);
        assert(s.videos >= 8 && s.keys == s.videos);
        assert(calls[KEYFRAME] >= 2); // once at setup, once for the core's request
        assert(calls[BITRATE_SET] == 1);
        FILE *evidence = fopen(LOG_PATH, "r"); assert(evidence);
        char line[600]; int idr_log = 0, warning = 0;
        while (fgets(line, sizeof line, evidence)) {
            idr_log |= strstr(line, "first idr: 6 bytes") != NULL;
            warning |= strstr(line, "picture may be black; send this log") != NULL;
        }
        fclose(evidence); assert(idr_log && warning);
        assert(arbitrator_starts == 1 && arbitrator_stops == 1);
        assert(vstop == 1 && vclose == 1 && freed == 1 && calls[CLEAR_CALLBACK] == 1 && calls[TERMINATE] == 1);
        assert(attachments == 1 && detached == 1);
        for (size_t j = 0; j < sizeof scratch; j++) assert(scratch[j] == 0xab);
        cases++;
    }

    for (scenario = VIDEO_OPEN_FAIL; scenario < SCENARIO_COUNT; scenario++) {
        profile = profiles[0];
        if (scenario == BAD_PROFILE) profile.width = 1920; // selector 3 with 1080p dimensions
        reset_fake();
        struct seen s; int rc;
        run_helper(&profile, &s, &rc, 1, 1);
        const int quarantined = scenario == TRANSPORT_FAIL;
        const int ends_ok = scenario == CLEANUP_MODE_QUERY_FAIL || scenario == CORE_CLOSES || scenario == MODE_OTHER || scenario == MODE_ZERO || scenario == STOP_SETUP || scenario == EOF_SETUP || scenario == STOP_HEADERS || scenario == STOP_ATTACH || scenario == EOF_ATTACH ||
                             scenario == STOP_MODE || scenario == EOF_MODE || scenario == MODE_QUERY_ONCE || scenario == MODE_120HZ || scenario == MODE_120HZ_STOP || scenario == MODE_TRANSITION || scenario == MODE_CHANGED || scenario == MODE_CHANGED_ZERO_PAUSE;
        if (scenario == BAD_PROFILE) {
            assert(rc == 1 && attachments == 0 && s.states[CAP_ERROR] == 1);
            cases++;
            continue;
        }
        assert(s.hello);
        assert((rc == 0) == ends_ok);
        if (scenario == CLEANUP_MODE_QUERY_FAIL) {
            assert(segment.cleanup_ok && !s.states[CAP_ERROR]);
            assert(vstop == 1 && vclose == 1 && detached == 1);
        }
        const int paused_reopen = scenario == MODE_CHANGED || scenario == MODE_CHANGED_ZERO_PAUSE || scenario == MODE_ZERO;
        const unsigned expected_att = paused_reopen ? 2u : 1u;
        assert(attachments == expected_att && detached == expected_att);
        for (size_t j = 0; j < sizeof scratch; j++) assert(scratch[j] == 0xab);
        if (scenario == STOP_ATTACH || scenario == EOF_ATTACH || scenario == STOP_MODE || scenario == EOF_MODE) {
            assert(rc == 0 && !s.videos && !calls[OPEN_VIDEO] && !vclose && !freed);
            assert(calls[TERMINATE] == (unsigned)(scenario == STOP_MODE || scenario == EOF_MODE));
            cases++; continue;
        }
        assert(calls[TERMINATE] == (quarantined ? 0u : expected_att));
        assert(calls[CLEAR_CALLBACK] == (paused_reopen ? 2u : (unsigned)(scenario != CALLBACK_FAIL && !quarantined && scenario != MODE_120HZ_STOP)));
        if (!ends_ok) assert(s.states[CAP_ERROR] == 1 && s.error[0]); // the core is told why
        if (scenario == CLOSE_FAIL) assert(!strcmp(s.error, "Capture cleanup failed."));
        if (scenario == CORE_CLOSES) assert(s.states[CAP_LIVE] == 1 && !s.states[CAP_ERROR] && s.videos >= 8 && vstop == 1 && vclose == 1 && freed == 1);
        if (scenario == STOP_SETUP || scenario == EOF_SETUP || scenario == STOP_HEADERS || scenario == SLOW_SETUP)
            assert(!s.states[CAP_LIVE] && !s.videos && vstop == 1 && vclose == 1 && !freed);
        if (scenario == HANDLE_READ_FAIL) assert(rc == 1 && !calls[START] && vclose == 0);
        if (paused_reopen) {
            assert(rc == 0 && s.states[CAP_RECOVERING] >= 1 && s.paused_states >= 1 && s.states[CAP_LIVE] == 2 && !s.states[CAP_ERROR]);
            assert(calls[OPEN_VIDEO] == 2 && vstop == 2 && vclose == 2 && s.frames_after_recovering >= 3 && s.profile_mode == 0x30);
            if (scenario == MODE_CHANGED_ZERO_PAUSE) assert(pause_trans_samples >= 6);
        }
        if (scenario == RESTORED_ABORT) {
            assert(vstop == 1 && vclose == 1 && freed == 1 && calls[TERMINATE] == 1);
            assert(!strstr(s.error, "cleanup failed"));
        }
        if (scenario == MODE_QUERY_FAIL) assert(strstr(s.error, "could not be checked"));
        if (scenario == MODE_QUERY_ONCE) assert(rc == 0 && s.videos >= 8);
        if (scenario == MODE_OTHER) assert(rc == 0 && s.videos >= 8 && !s.states[CAP_ERROR]);
        if (scenario == VIDEO_OPEN_FAIL) {
            assert(vclose == 0);
            FILE *file = fopen(LOG_PATH, "r"); assert(file);
            char line[600]; int found = 0;
            while (fgets(line, sizeof line, file))
                if (strstr(line, "OpenVideo failed: result=0xffffffffffffffff mode=0x30 profile=1280x720@30 bitrate=10000000")) found = 1;
            fclose(file); assert(found);
        }
        if (scenario == VIDEO_START_FAIL) assert(vstop == 1 && vclose == 1);
        if (scenario == MODE_120HZ || scenario == MODE_TRANSITION) {
            assert(rc == 0 && s.states[CAP_RECOVERING] >= 1 && s.paused_states >= 1 && s.states[CAP_LIVE] == 1 && !s.states[CAP_ERROR]);
            assert(calls[OPEN_VIDEO] == 1 && s.profile_mode == 0x30 && s.videos >= 8);
        }
        if (scenario == MODE_120HZ_STOP)
            assert(rc == 0 && s.states[CAP_RECOVERING] >= 1 && s.paused_states >= 1 && !s.states[CAP_LIVE] && !s.states[CAP_ERROR] && !calls[OPEN_VIDEO] && !s.videos);
        if (scenario == READ_NOTHING_START) assert(!s.videos && !s.states[CAP_RECOVERING] && attachments == 1);
        if (scenario == NO_IDR) assert(s.videos == 0 && !s.states[CAP_LIVE] && calls[KEYFRAME] >= 2);
        if (scenario == BAD_HEADERS) assert(s.headers == 0 && s.videos == 0);
        if (scenario == VIDEO_OVERSIZE || scenario == TRANSPORT_FAIL) assert(attachments == 1 && s.videos == 0);
        if (quarantined) assert(calls[CLOSE] == 0 && calls[REMOTE_FREE] == 0);
        if (scenario == CLOSE_FAIL) assert(s.states[CAP_ERROR] == 1 && strstr(s.error, "cleanup failed"));
        cases++;
    }

    // One empty read continues in the same session without recovery.
    {
        scenario = READ_NOTHING_ONCE; profile = profiles[0]; reset_fake();
        struct seen s; int rc;
        run_helper(&profile, &s, &rc, 1, 1);
        assert(rc == 0 && s.videos >= 8 && !s.states[CAP_ERROR] && !s.states[CAP_RECOVERING]);
        assert(attachments == 1 && vstop == 1 && vclose == 1);
        cases++;
    }

    // Recovery as RECOVERY.md: 0x81950009 or persistent 0x81950002, three equal nonzero mode readings, a clean
    // teardown, a fresh session with its own SPS/PPS; at most RECOVERY_MAX reopens a minute.
    for (scenario = RECOVER_OK; scenario <= RECOVER_LAST; scenario++) {
        profile = profiles[0];
        reset_fake();
        struct seen s; int rc;
        run_helper(&profile, &s, &rc, 1, 1);
        const int reopens = scenario == RECOVER_OK || scenario == RECOVER_ZERO_MODE || scenario == RECOVER_EARLY_MODE || scenario == RECOVER_REOPEN_FAIL ||
                            scenario == RECOVER_SECOND_FAULT || scenario == RECOVER_NOTHING || scenario == RECOVER_NOTHING_ALWAYS ||
                            scenario == RECOVER_120HZ || scenario == RECOVER_WINDOW_ELAPSED || scenario == RECOVER_WINDOW_EXHAUSTED;
        const unsigned expected = (scenario == RECOVER_WINDOW_ELAPSED || scenario == RECOVER_WINDOW_EXHAUSTED) ? RECOVERY_MAX + 2 :
                                  (scenario == RECOVER_SECOND_FAULT || scenario == RECOVER_NOTHING_ALWAYS) ? RECOVERY_MAX + 1 : reopens ? 2 : 1;
        assert(s.hello);
        assert(attachments == expected && detached == expected && calls[OPEN_VIDEO] == expected);
        assert(calls[TERMINATE] == (scenario == RECOVER_TRANSPORT ? 0 : expected));
        for (size_t j = 0; j < sizeof scratch; j++) assert(scratch[j] == 0xab);
        if (scenario == RECOVER_OK || scenario == RECOVER_ZERO_MODE || scenario == RECOVER_EARLY_MODE || scenario == RECOVER_NOTHING || scenario == RECOVER_120HZ ||
            scenario == RECOVER_WINDOW_ELAPSED) {
            assert(rc == 0 && s.states[CAP_RECOVERING] >= (expected - 1) && s.states[CAP_LIVE] == expected && !s.states[CAP_ERROR]);
            if (scenario == RECOVER_120HZ) assert(s.paused_states >= 1);
            if (scenario == RECOVER_ZERO_MODE) {
                assert(error_fired && pause_trans_samples == 1 && mode_samples >= 3);
                assert(now_ms() - pause_zero_since >= RECOVERY_ZERO_PAUSE_MS);
                assert(s.paused_states >= 3); // initial pause plus heartbeats at 5 s and 10 s
            }
            if (scenario == RECOVER_WINDOW_ELAPSED)
                assert(s.states[CAP_RECOVERING] == RECOVERY_MAX + 1);
            assert(s.headers == expected && s.profiles == expected && s.profile_mode == 0x13c); // re-read SPS/PPS, new mode
            assert(s.frames_after_recovering >= 3 && s.keys >= 1);
            assert(calls[KEYFRAME] >= expected + 1); // an IDR requested in each session
            assert(vclose == expected && vstop == expected);
        } else {
            assert(rc == 1 && s.states[CAP_ERROR] == 1 && s.error[0]);
            if (scenario == RECOVER_BAD_CLEANUP || scenario == RECOVER_TRANSPORT || scenario == RECOVER_UNKNOWN_ERROR)
                assert(s.states[CAP_LIVE] == 1);
            if (scenario == RECOVER_UNKNOWN_ERROR)
                assert(!s.states[CAP_RECOVERING]);
            if (scenario == RECOVER_REOPEN_FAIL) assert(s.states[CAP_LIVE] == 1 && s.states[CAP_RECOVERING] == 1);
            if (scenario == RECOVER_SECOND_FAULT || scenario == RECOVER_NOTHING_ALWAYS) // every reopen faults again: RECOVERY_MAX reopens, then the error
                assert(s.states[CAP_RECOVERING] == RECOVERY_MAX && s.states[CAP_LIVE] == RECOVERY_MAX + 1);
            if (scenario == RECOVER_WINDOW_EXHAUSTED)
                assert(s.states[CAP_RECOVERING] == RECOVERY_MAX + 1 && s.states[CAP_LIVE] == RECOVERY_MAX + 2);
        }
        cases++;
    }

    // A missing connection file and a core that never sends a start are clean failures: nothing
    // attached, nothing touched.
    scenario = OK; profile = profiles[0]; reset_fake();
    {
        struct seen s; int rc;
        run_helper(&profile, &s, &rc, 0, 1);
        assert(rc == 1 && attachments == 0 && !s.hello);
        reset_fake();
        run_helper(&profile, &s, &rc, 1, 0);
        assert(rc == 1 && attachments == 0 && s.hello);
        cases += 2;
    }
    fclose(log_file); log_file = NULL;
    cases += supervisor_cases();
    unlink(ABI_CACHE_PATH); unlink(ABI_CACHE_PATH ".tmp");
    unlink(CONN_FILE); unlink(LOCK_PATH); unlink(LOG_PATH);
    unlink(LOG_PREV_PATH); unlink(LOG_PATH ".lock");
    assert(!chdir("/") && !rmdir(dir));
    printf("PASS: %d helper lifecycle/recovery cases (4 profiles, failures, recovery, mode guard); no hardware calls performed\n", cases);
    return 0;
}
