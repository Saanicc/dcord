// SPDX-License-Identifier: GPL-3.0-only
// Direct encoder lifecycle/recovery with fake Avcap2/RA and a real loopback core.
#define CAPTURE_NO_MAIN 1
#define CAPTURE_QUIET 1
#define CAP_DIR "."
#define CONN_FILE "./helper-test.conn"
#define LOCK_PATH "./helper-test.lock"
#define LOG_PATH "./helper-test.log"
#define LOG_PREV_PATH "./helper-test.prev.log"
#define OPEN_RETRY_US 1000u
#define RA_GRANT_MS 30u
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
#include <stdatomic.h>
#include <stdint.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <stdarg.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>

struct start_req;
struct recovery_window;
static int test_capture_session(const struct start_req *, const struct recovery_window *, int);
#define RUN_CAPTURE_SESSION test_capture_session
static int session_stop_race, fail_busy_mode, expire_before_open;
static atomic_int flock_interrupts, flock_calls;
static int test_flock(int fd, int operation)
{
    atomic_fetch_add(&flock_calls, 1);
    if (atomic_exchange(&flock_interrupts, 0)) { errno = EINTR; return -1; }
    return flock(fd, operation);
}
#define flock test_flock

static _Atomic uint64_t test_clock_offset_ms, test_clock_fixed_ms;
static atomic_int test_clock_fixed, watchdog_clock_reads, watchdog_exits, watchdog_exit_status;
static void test_watchdog_exit(int status);
#define WATCHDOG_EXIT(status) test_watchdog_exit(status)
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
    if (!r && clk == CLOCK_MONOTONIC && atomic_load(&test_clock_fixed)) {
        uint64_t fixed = atomic_load(&test_clock_fixed_ms);
        t->tv_sec = (time_t)(fixed / 1000);
        t->tv_nsec = (long)(fixed % 1000) * 1000000;
        atomic_fetch_add(&watchdog_clock_reads, 1);
        return 0;
    }
    if (!r && clk == CLOCK_MONOTONIC) {
        uint64_t off = atomic_load(&test_clock_offset_ms);
        uint64_t ns = (uint64_t)t->tv_nsec + (off % 1000u) * 1000000ull;
        t->tv_sec += (time_t)(off / 1000u + ns / 1000000000ull);
        t->tv_nsec = (long)(ns % 1000000000ull);
    }
    return r;
}

static unsigned cache_accesses;
static int test_open(const char *path, int flags, ...)
{
    if (!strcmp(path, CAP_DIR "/capture-layout") || !strcmp(path, CAP_DIR "/capture-layout.tmp"))
        cache_accesses++;
    if (!(flags & O_CREAT)) return open(path, flags);
    va_list ap; va_start(ap, flags);
    mode_t mode = (mode_t)va_arg(ap, int); va_end(ap);
    return open(path, flags, mode);
}
#define open test_open
#define clock_gettime test_clock_gettime
#define ioctl test_ioctl
#include "../src/helper.c"
#undef open
#undef clock_gettime
#undef flock
#undef ioctl
#undef main
#include <assert.h>

static int test_capture_session(const struct start_req *request, const struct recovery_window *window, int paused)
{
    enum session_end end = capture_session(request, window, paused);
    if (session_stop_race && (end == SESS_PAUSED || end == SESS_RECOVERABLE || !segment.cleanup_ok)) {
        if (session_stop_race == 1) quit = 1;
        else if (session_stop_race == 2) stop_requested = 1;
        else net_dead = 1;
    }
    return end;
}

enum scenario { OK, VIDEO_OPEN_FAIL, VIDEO_START_FAIL, BAD_HEADERS, VIDEO_OVERSIZE, CALLBACK_FAIL,
                NO_IDR, MODE_120HZ, MODE_120HZ_STOP, CLOSE_FAIL, MODE_TRANSITION, MODE_CHANGED, MODE_CHANGED_ZERO_PAUSE, CORE_CLOSES, BAD_PROFILE,
                STOP_SETUP, EOF_SETUP, STOP_HEADERS, SLOW_SETUP, MODE_OTHER, MODE_ZERO, STOP_ATTACH, EOF_ATTACH, STOP_MODE, EOF_MODE, MODE_QUERY_ONCE, MODE_QUERY_FAIL,
                CHANGE_STATE_FAIL, READ_NOTHING_START, CLEANUP_MODE_QUERY_FAIL,
                SCENARIO_COUNT, READ_NOTHING_ONCE,
                RECOVER_OK, RECOVER_ZERO_MODE, RECOVER_REOPEN_FAIL, RECOVER_SECOND_FAULT, RECOVER_BAD_CLEANUP,
                RECOVER_UNKNOWN_ERROR, RECOVER_120HZ, RECOVER_EARLY_MODE, RECOVER_NOTHING,
                RECOVER_NOTHING_ALWAYS, RECOVER_WINDOW_ELAPSED, RECOVER_WINDOW_EXHAUSTED,
                RECOVER_LAST = RECOVER_WINDOW_EXHAUSTED, RA_TIMEOUT, RA_REFUSED, RA_REVOKED, REVOKE_STREAM, RA_RUNNING_FAIL, RA_LIST_FAIL, INIT_FAIL, REVOKE_MODE, REVOKE_KEY };
static enum scenario scenario;
static unsigned trace[4096], trace_count, calls[FUNCTION_COUNT];
static unsigned vstop, vclose, unregistered, sessions, mode_samples, reads_in_session, mode_calls_in_session;
static uint64_t pause_zero_since;
static unsigned pause_trans_samples;
static int force_read_pause;
static uint32_t forced_pause_mode;
static int error_fired, arbitrator_running;
static unsigned arbitrator_starts, arbitrator_stops;
static int cleanup_error = -1, cleanup_function = -1;
static int layout_test, accept_shift, open_result, start_result, busy_left, cancel_open;
static int pause_race, pause_gate, pause_samples, stop_after_reads, busy_mode, preserve_stable;
static unsigned pause_after_reads, busy_step_ms;
static uint64_t busy_for_ms, busy_started_ms, last_open_ms;
static uint32_t opened_mode;
static int attempted_shifts[64];
static unsigned attempted_count;
static const intptr_t video_handle = 0x1234567800000012ull;
static const uint8_t real_sps[] = {
    0x67,0x4d,0x40,0x28,0x91,0x8a,0x01,0x40,0x16,0xec,0x05,0xa8,0x08,0x08,
    0x0a,0x00,0x00,0x1f,0x48,0x00,0x07,0x53,0x01,0x13,0x43,0xc7,0xc5,0x40
};
static struct start_req profile;
static _Atomic int fake_core_fd = -1;
static void send_simple(int fd, uint8_t type);
static int recovery_scenario(void) { return scenario >= RECOVER_OK && scenario <= RECOVER_LAST; }
static int hit(unsigned id)
{
    calls[id]++;
    if (trace_count < sizeof trace / sizeof *trace) trace[trace_count++] = id;
    return cleanup_function == (int)id ? cleanup_error : 0;
}
static int fake_reg(int id, void *callback, void *user)
{
    assert(id == RESOURCE && callback == (void *)resource_event && !user);
    hit(RA_REGISTER);
    assert(calls[INITIALIZE] && mode_calls_in_session >= 3);
    if (pause_gate) assert(pause_samples >= 8 && !arbitrator_running);
    if (scenario == CALLBACK_FAIL) return -1;
    sessions++;
    if (scenario == STOP_ATTACH) send_simple(fake_core_fd, CAP_STOP);
    if (scenario == EOF_ATTACH) shutdown(fake_core_fd, SHUT_WR);
    return 0;
}
static int fake_unreg(int id)
{
    assert(id == RESOURCE && !arbitrator_running);
    unregistered++;
    return hit(RA_UNREGISTER);
}
static int fake_list(int32_t *active)
{
    if (pause_gate) assert(pause_samples >= 8);
    hit(RA_LIST); memset(active, 0, 32 * sizeof *active);
    return scenario == RA_LIST_FAIL ? -1 : 0;
}
static int fake_request(int id, const char *state, void *data, int pid)
{
    assert(id == RESOURCE && !data && pid == getpid());
    int result = hit(RA_REQUEST);
    if (!strcmp(state, "RUNNING")) {
        assert(!arbitrator_running); arbitrator_running = 1; arbitrator_starts++;
        if (pause_gate && pause_samples < 8) return -1;
        if (scenario == RA_RUNNING_FAIL || scenario == CHANGE_STATE_FAIL) return -1;
        uint8_t grant = scenario == RA_REFUSED ? 2 : 1;
        if (scenario == RA_REVOKED) resource_event(RESOURCE, 2, NULL);
        else if (scenario != RA_TIMEOUT) resource_event(RESOURCE, 1, &grant);
        if (expire_before_open) atomic_fetch_add(&test_clock_offset_ms, 100001);
        return 0;
    }
    assert(!strcmp(state, "STOP") && arbitrator_running);
    arbitrator_running = 0; arbitrator_stops++;
    return result;
}
static int fake_init(void)
{
    hit(INITIALIZE); reads_in_session = mode_calls_in_session = 0;
    if (calls[INITIALIZE] == 2 && scenario != RECOVER_ZERO_MODE) { pause_zero_since = now_ms(); pause_trans_samples = 0; }
    return scenario == INIT_FAIL ? -1 : 0;
}
static int fake_terminate(void) { return hit(TERMINATE); }
static int fake_mode(int *output)
{
    hit(MODE);
    if (fail_busy_mode && calls[OPEN_VIDEO]) return -1;
    if (pause_race && arbitrator_running && calls[OPEN_VIDEO] && reads_in_session >= pause_after_reads) {
        *output = forced_pause_mode;
        if (preserve_stable == 1 || preserve_stable == 3) { segment.paused_display = 1; segment.stable_mode = 0; }
        else if (preserve_stable == 2) segment.stable_mode = 0x13c;
        resource_event(RESOURCE, 2, NULL);
        return 0;
    }
    if (pause_gate) {
        assert(!arbitrator_running || pause_samples >= 8);
        mode_calls_in_session++;
        *output = ++pause_samples <= 5 ? (int)forced_pause_mode : 0x30;
        return 0;
    }
    if (busy_mode && calls[OPEN_VIDEO]) {
        *output = busy_mode;
        return 0;
    }
    if (scenario == REVOKE_MODE && calls[INITIALIZE] == 1 && reads_in_session >= 2) resource_event(RESOURCE, 2, NULL);
        if (force_read_pause && error_fired) {
            *output = forced_pause_mode;
            return 0;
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
        if (scenario == MODE_TRANSITION) *output = mode_calls_in_session <= 6 ? 0 : 0x30;
        else if (scenario == MODE_120HZ) *output = mode_calls_in_session <= 6 ? 0x40 : 0x30;
        else if (scenario == MODE_120HZ_STOP) *output = 0x40;
        else if (scenario == MODE_CHANGED && calls[INITIALIZE] > 1)
            *output = mode_calls_in_session <= 6 ? 0x40 : 0x30;
        else if (scenario == MODE_CHANGED_ZERO_PAUSE && calls[INITIALIZE] > 1) {
            // Transitional mode 0 longer than both MODE_WAIT_MS and START_WAIT_MS, then jitter, then 0x30.
            if (now_ms() - pause_zero_since < MODE_WAIT_MS + 150) {
                *output = 0;
            } else {
                pause_trans_samples++;
                *output = pause_trans_samples == 1 ? 0x31 :
                                               pause_trans_samples == 2 ? 0 :
                                               pause_trans_samples == 3 ? 0x40 : 0x30;
            }
        }
        else if (scenario == RECOVER_EARLY_MODE && calls[INITIALIZE] == 1 && reads_in_session && !error_fired) *output = 0;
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
                *output = sample;
            } else {
                mode_samples++;
                *output = 0x13c;
            }
        }
        else if (recovery_scenario() && error_fired && calls[INITIALIZE] == 1) {
            mode_samples++;
            *output = scenario == RECOVER_120HZ ? 0x40 : 0x13c;
        } else if (scenario == RECOVER_120HZ && calls[INITIALIZE] > 1)
            *output = mode_calls_in_session <= 6 ? 0x40 : 0x13c;
        else if (recovery_scenario() && calls[INITIALIZE] > 1) *output = 0x13c;
        else *output = calls[READ_VIDEO] > 0 ?
            (scenario == MODE_CHANGED || scenario == MODE_CHANGED_ZERO_PAUSE) ? 0x40 : scenario == MODE_OTHER ? 0x31 : scenario == MODE_ZERO && calls[INITIALIZE] == 1 ? 0 : 0x30 : 0x30;
    return 0;
}
static int fake_open(intptr_t *handle, const void *config, uint8_t flags)
{
    const uint8_t *record = config;
    last_open_ms = now_ms();
    hit(OPEN_VIDEO); assert(!flags && owned());
    int shift = (int)cap_get32(record) - 0x2e0;
    if (attempted_count < sizeof attempted_shifts / sizeof *attempted_shifts) attempted_shifts[attempted_count++] = shift;
    assert(cap_get32(record + 0x18) == profile.selector);
    assert(cap_get32(record + 0x1c) == profile.fps_flag);
    assert(cap_get32(record + 0x28) == RESOURCE);
    if (profile.h265 && cap_hardware_h265(firmware_sdk)) {
        uint64_t memory_size; memcpy(&memory_size, record + 0x198, 8);
        assert(!shift && memory_size == 0x50 && cap_get32(record + 0x1a0) == 1);
        assert(record[0x1a8] == 0x12 && record[0x1c8] == 0x34);
    }
    if (shift >= 0) {
        assert(cap_get32(record + 0xc8) == profile.bitrate && cap_get32(record + 0xcc) == profile.bitrate);
        assert(cap_get32(record + 0xd0) == (uint32_t)((uint64_t)profile.bitrate * 1001 / (profile.fps * 1000u)));
    }
    opened_mode = cap_get32(record + 0x2a0 + shift);
    assert(opened_mode != 0x40);
    if (cancel_open && calls[OPEN_VIDEO] == 2) {
        if (cancel_open == 1) quit = 1;
        else if (cancel_open == 2) stop_requested = 1;
        else if (cancel_open == 3) resource_event(RESOURCE, 2, NULL);
        else atomic_fetch_add(&test_clock_offset_ms, 100001);
    }
    if (layout_test == 3 && shift == 0) return (int32_t)0x81950001u;
    if (layout_test == 3 && shift == -0x18) return -2;
    if (layout_test == 1 && shift != accept_shift) return open_result;
    if (busy_for_ms && sessions == 1) {
        if (!busy_started_ms) busy_started_ms = now_ms();
        if (now_ms() - busy_started_ms < busy_for_ms) {
            atomic_fetch_add(&test_clock_offset_ms, busy_step_ms);
            return (int32_t)OPEN_BUSY;
        }
    }
    if (busy_left) { busy_left--; return (int32_t)OPEN_BUSY; }
    if (scenario == VIDEO_OPEN_FAIL || (scenario == RECOVER_REOPEN_FAIL && sessions > 1)) return (int32_t)CAPTURE_STUCK;
    if (scenario == RECOVER_ZERO_MODE && sessions > 1) {
        assert(now_ms() - pause_zero_since >= RECOVERY_ZERO_PAUSE_MS);
        assert(pause_trans_samples == 1 && mode_samples >= 3);
    }
    *handle = video_handle;
    return 0;
}
static int fake_start(intptr_t handle)
{
    hit(START); assert(handle == video_handle && owned());
    if (scenario == STOP_SETUP) send_simple(fake_core_fd, CAP_STOP);
    if (scenario == EOF_SETUP) shutdown(fake_core_fd, SHUT_WR);
    if (scenario == SLOW_SETUP) usleep(START_WAIT_MS * 1000 + 10000);
    if (scenario == VIDEO_START_FAIL) return -2;
    return layout_test && attempted_shifts[attempted_count - 1] != accept_shift ? start_result : 0;
}
static int fake_stop(intptr_t handle) { assert(handle == video_handle); vstop++; return hit(STOP); }
static int fake_close(intptr_t handle)
{
    assert(handle == video_handle); vclose++;
    int rc = hit(CLOSE);
    return scenario == CLOSE_FAIL || scenario == RECOVER_BAD_CLEANUP ? -1 : rc;
}
static int fake_headers(intptr_t handle, void *block)
{
    uint8_t *p = block;
    uint64_t size; memcpy(&size, p, 8);
    hit(HEADERS); assert(handle == video_handle && owned() && size == 0x1a8);
    if (scenario == STOP_HEADERS) { send_simple(fake_core_fd, CAP_STOP); return 0; }
    put64(p, 0x10, (scenario == BAD_HEADERS || (layout_test == 3 && attempted_shifts[attempted_count - 1] == 8)) ? 129 : sizeof real_sps); put64(p, 0x98, 2);
    memcpy(p + 0x18, real_sps, sizeof real_sps); p[0xa0] = 0x68; p[0xa1] = 0xee;
    if (profile.h265 && cap_hardware_h265(firmware_sdk)) {
        for (unsigned i = 0; i < 3; i++) {
            size_t off = (size_t[]){0x120, 0x10, 0x98}[i];
            put64(p, off, scenario == BAD_HEADERS ? 129 : 2);
            p[off + 8] = (uint8_t)((32 + i) << 1); p[off + 9] = 1;
        }
    }
    return 0;
}
static int fake_keyframe(intptr_t handle)
{
    assert(handle == video_handle && owned());
    if (scenario == REVOKE_KEY && sessions == 1 && reads_in_session >= 2) resource_event(RESOURCE, 2, NULL);
    return hit(KEYFRAME);
}
static int big_idr; // 1: IDRs are 4000 bytes (a real picture), else 6
static int fake_read(intptr_t handle, void *buffer, size_t capacity, void *desc, uint32_t flags)
{
    uint8_t *video_mem = buffer;
    uint64_t size; memcpy(&size, desc, 8);
    hit(READ_VIDEO);
    assert(handle == video_handle && capacity == FRAME_CAP && size == 0x70 && flags == 1 && owned());
    usleep(1000); reads_in_session++;
    if (stop_after_reads && reads_in_session >= (unsigned)stop_after_reads) quit = 1;
    if (scenario == REVOKE_STREAM && sessions == 1 && reads_in_session == 3) {
        resource_event(RESOURCE, 2, NULL); return (int32_t)0x81950009u;
    }
        if (force_read_pause) { error_fired = 1; return (int64_t)(int32_t)0x81950009u; }
        if (scenario == READ_NOTHING_START || (scenario == READ_NOTHING_ONCE && reads_in_session == 3)) return (int64_t)(int32_t)0x81950002u;
        if ((scenario == RECOVER_NOTHING || scenario == RECOVER_NOTHING_ALWAYS) &&
            (sessions == 1 || scenario == RECOVER_NOTHING_ALWAYS) && reads_in_session >= 3) {
            error_fired = 1;
            return (int64_t)(int32_t)0x81950002u;
        }
        if (recovery_scenario() && scenario != RECOVER_NOTHING && scenario != RECOVER_NOTHING_ALWAYS &&
            sessions == 1 && reads_in_session == 3) {
            error_fired = 1;
            if (scenario == RECOVER_ZERO_MODE) pause_zero_since = now_ms();
            if (scenario == RECOVER_UNKNOWN_ERROR) return (int64_t)(int32_t)0x81950001u;
            return (int64_t)(int32_t)0x81950009u;
        }
        // R7-12: advance the monotonic clock deterministically inside live reads so session 5
        // starts with all 4 reopens in the rolling minute, then ages the oldest reopen out.
        if ((scenario == RECOVER_WINDOW_ELAPSED || scenario == RECOVER_WINDOW_EXHAUSTED) && reads_in_session == 2) {
            if (sessions == 2 || sessions == 3)
                atomic_fetch_add(&test_clock_offset_ms, (uint64_t)RECOVERY_WINDOW_MS / 3u);
            else if (sessions == RECOVERY_MAX + 1)
                atomic_fetch_add(&test_clock_offset_ms, (uint64_t)RECOVERY_WINDOW_MS / 3u + 5000u);
        }
        if (scenario == RECOVER_SECOND_FAULT && sessions > 1 && reads_in_session == 3)
            return (int64_t)(int32_t)0x81950009u;
        if (scenario == RECOVER_WINDOW_ELAPSED && sessions > 1 && sessions <= RECOVERY_MAX + 1 && reads_in_session == 3)
            return (int64_t)(int32_t)0x81950009u;
        if (scenario == RECOVER_WINDOW_EXHAUSTED && sessions > 1 && reads_in_session == 3)
            return (int64_t)(int32_t)0x81950009u;
        if (scenario == VIDEO_OVERSIZE) return FRAME_CAP + 1;
        // an IDR, or (second read on) a P slice, as Annex-B access units
        if (scenario == NO_IDR || (reads_in_session % 2 == 0 && scenario != OK)) memcpy(video_mem, "\0\0\0\1\x41\x80", 6);
        else memcpy(video_mem, "\0\0\0\1\x65\x80", 6);
        if (big_idr && video_mem[4] == 0x65) { memset(video_mem + 6, 0x55, 3994); return 4000; }
        return 6;
}
static int reserve_result;
static int fake_reserve(const void *request, void *a, void *b)
{
    hit(RESERVE_MEMORY);
    const uint8_t *r = request;
    uint64_t size; memcpy(&size, r, 8);
    assert(size == 0x90 && cap_get32(r + 0x24) == 1 && cap_get32(r + 0x20) == 0);
    memset(a, 0x12, 0x20); memset(b, 0x34, 0x20);
    return reserve_result;
}
static int fake_free(void *a, void *b)
{
    assert(((uint8_t *)a)[0] == 0x12 && ((uint8_t *)b)[0] == 0x34);
    return hit(FREE_MEMORY);
}
static int fake_read2(intptr_t handle, void *buffer, size_t cap, void *desc, uint32_t flags)
{
    hit(READ_VIDEO2);
    uint64_t size; memcpy(&size, desc, 8);
    assert(handle == video_handle && cap == FRAME_CAP && size == 0x88 && flags == 1);
    assert(!calls[READ_VIDEO]);
    if (scenario == VIDEO_OVERSIZE) return FRAME_CAP + 1;
    usleep(1000);
    uint8_t *p = buffer;
    memcpy(p, "\0\0\0\1", 4);
    p[4] = (uint8_t)((19 + reads_in_session++ % 3) << 1); p[5] = 1;
    if (big_idr) { memset(p + 6, 0x55, 3994); return 4000; }
    return 6;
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
    cap_pack_header(m, CAP_START, r->h265 ? CAP_START_H265 : 0, 24);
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
    atomic_store(&watchdog_stop, 0);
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
        unsigned want_videos = ((scenario == REVOKE_STREAM || scenario == REVOKE_MODE || scenario == REVOKE_KEY) || scenario == RECOVER_OK || scenario == RECOVER_ZERO_MODE || scenario == RECOVER_NOTHING || scenario == RECOVER_120HZ || scenario == MODE_CHANGED || scenario == MODE_CHANGED_ZERO_PAUSE || scenario == MODE_ZERO) ? 6 :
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
                assert((hh.len == 6 || (big_idr && hh.len == 4000)) && !memcmp(buf, "\0\0\0\1", 4));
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
            const int need_post_recover = (scenario == REVOKE_STREAM || scenario == REVOKE_MODE || scenario == REVOKE_KEY) || scenario == RECOVER_OK || scenario == RECOVER_ZERO_MODE || scenario == RECOVER_NOTHING || scenario == RECOVER_120HZ || scenario == MODE_CHANGED || scenario == MODE_CHANGED_ZERO_PAUSE || scenario == MODE_ZERO;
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
    assert(atomic_load(&watchdog_stop));
    *rc_out = (int)(intptr_t)res;
    assert(arbitrator_stops == arbitrator_starts);
    return 0;
}

static void reset_fake(void)
{
    session_stop_race = fail_busy_mode = expire_before_open = 0;
    force_read_pause = layout_test = busy_left = error_fired = arbitrator_running = cancel_open = 0;
    pause_race = pause_gate = pause_samples = stop_after_reads = busy_mode = preserve_stable = 0;
    pause_after_reads = opened_mode = busy_step_ms = 0;
    busy_for_ms = busy_started_ms = last_open_ms = 0;
    big_idr = opened_shift = opened_by_discovery = 0;
    cleanup_function = -1; cleanup_error = -1;
    open_result = (int32_t)0x81950001u; start_result = 0; accept_shift = 0;
    trace_count = attempted_count = 0;
    winner = (struct layout_cache){0}; have_winner = 0; layout_attempts = 0;
    unlink(LAYOUT_CACHE_PATH); unlink(LAYOUT_CACHE_PATH ".tmp");
    atomic_store(&test_clock_offset_ms, 0);
    memset(calls, 0, sizeof calls);
    vstop = vclose = unregistered = sessions = mode_samples = reads_in_session = mode_calls_in_session = 0;
    pause_zero_since = 0; pause_trans_samples = 0;
    arbitrator_starts = arbitrator_stops = 0;
    firmware_sdk = 0x13000000u; api_state = 1;
    avcap = (struct avcap_api){fake_reg, fake_unreg, fake_request, fake_list, fake_init, fake_terminate,
                             fake_mode, fake_open, fake_start, fake_stop, fake_close, fake_headers, fake_keyframe, fake_read, fake_read2, fake_reserve, fake_free};
    reserve_result = 0;
}

static const struct start_req profiles[] = {
    {3, 0, 10000000, 1280, 720, 30, 0}, {3, 1, 10000000, 1280, 720, 60, 0},
    {4, 0, 15000000, 1920, 1080, 30, 0}, {4, 1, 15000000, 1920, 1080, 60, 0},
};

static void test_watchdog_exit(int status)
{
    atomic_store(&watchdog_exit_status, status);
    atomic_fetch_add(&watchdog_exits, 1);
}

static void wait_atomic(atomic_int *value)
{
    // Use real time here: the watchdog's clock stays fixed until the test advances it.
    struct timespec start, now; assert(!clock_gettime(CLOCK_MONOTONIC, &start));
    while (!atomic_load(value)) {
        assert(!clock_gettime(CLOCK_MONOTONIC, &now));
        assert(now.tv_sec - start.tv_sec < 3);
        usleep(1000);
    }
}

static int watchdog_cases(void)
{
    for (int phase = 0; phase < 7; phase++) {
        atomic_store(&test_clock_fixed_ms, 100000);
        atomic_store(&test_clock_fixed, 1);
        atomic_store(&watchdog_clock_reads, 0);
        atomic_store(&watchdog_exits, 0);
        atomic_store(&watchdog_exit_status, 0);
        atomic_store(&watchdog_stop, 0);
        atomic_store(&progress.heartbeat_ms, 100000);
        atomic_store(&progress.function, READ_VIDEO + 1);
        quit = phase == 4;
        int held_fd = -1;
        if (phase == 5) assert(!pthread_mutex_lock(&log_mutex));
        if (phase == 6) {
            held_fd = open(LOG_PATH ".lock", O_CREAT | O_RDWR, 0600);
            assert(held_fd >= 0 && !flock(held_fd, LOCK_EX));
        }
        pthread_t thread; assert(!pthread_create(&thread, NULL, watchdog_run, NULL));
        wait_atomic(&watchdog_clock_reads);
        if ((phase >= 1 && phase <= 3) || phase >= 5) {
            atomic_store(&test_clock_fixed_ms, 100000 + WATCHDOG_SOFT_MS);
            wait_atomic(&quit);
        }
        if (phase == 2 || phase >= 5) {
            atomic_store(&test_clock_fixed_ms, 100000 + WATCHDOG_HARD_MS);
            wait_atomic(&watchdog_exits);
        } else if (phase == 3) {
            uint64_t resumed = 100000 + WATCHDOG_SOFT_MS + TERM_GRACE_MS;
            atomic_store(&progress.heartbeat_ms, resumed);
            atomic_store(&test_clock_fixed_ms, resumed);
            wait_atomic(&watchdog_exits);
        } else if (phase == 4) {
            // External quit gets the same grace bound, even with a fresh heartbeat.
            atomic_store(&progress.heartbeat_ms, 100000 + TERM_GRACE_MS);
            atomic_store(&test_clock_fixed_ms, 100000 + TERM_GRACE_MS);
            wait_atomic(&watchdog_exits);
        } else {
            atomic_store(&watchdog_stop, 1);
        }
        assert(!pthread_join(thread, NULL));
        if (phase == 5) assert(!pthread_mutex_unlock(&log_mutex));
        if (held_fd >= 0) close(held_fd);
        assert(atomic_load(&watchdog_exits) == (phase >= 2));
        if (phase >= 2) assert(atomic_load(&watchdog_exit_status) == 1);
        if (!phase) assert(!quit);
        atomic_store(&test_clock_fixed, 0);
    }
    FILE *file = fopen(LOG_PATH, "r"); assert(file);
    char line[600]; int stage = 0;
    while (fgets(line, sizeof line, file))
        if (strstr(line, "watchdog exiting capture process; stage=ReadVideo; encoder cleanup unconfirmed")) stage = 1;
    fclose(file); assert(stage);
    atomic_store(&watchdog_stop, 1); quit = 0; beat();
    return 7;
}

static void log_cases(void)
{
    atomic_store(&flock_calls, 0); atomic_store(&flock_interrupts, 1);
    log_write("EINTR retry fixture\n");
    assert(atomic_load(&flock_calls) == 2 && !atomic_load(&flock_interrupts));
    unlink(LOG_PATH);
    assert(!symlink("log-victim", LOG_PATH));
    log_line("must not follow symlink");
    assert(access("log-victim", F_OK) == -1);
    unlink(LOG_PATH);
    FILE *sized = log_open(); assert(sized);
    assert(!ftruncate(fileno(sized), LOG_LIMIT - 10)); fclose(sized);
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
    for (int hevc = 0; hevc < 2; hevc++) {
        int pair[2]; assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
        net_fd = pair[0]; net_dead = stop_requested = key_requested = 0; inbox_len = 0;
        struct start_req request = profiles[0], parsed = {0}; int got = 0;
        request.h265 = hevc;
        send_start(pair[1], &request);
        net_poll(&parsed, &got, 100);
        assert(got && !net_dead && !memcmp(&request, &parsed, sizeof request));
        close(pair[0]); close(pair[1]); net_fd = -1;
    }
    const uint8_t types[] = {CAP_START, CAP_STOP, CAP_KEYFRAME};
    for (unsigned i = 0; i < sizeof types; i++) {
        for (int flags = 0; flags < 2; flags++) {
            int pair[2]; assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
            net_fd = pair[0]; net_dead = stop_requested = key_requested = 0; inbox_len = 0;
            uint8_t message[CAP_HEADER_BYTES + 24] = {0};
            uint32_t len = flags ? (i ? 0 : 24) : 1;
            cap_pack_header(message, types[i], flags ? (i ? CAP_KEY : 2) : 0, len);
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
            assert(!segment.frames && segment.paused_display && vstop == 1 && vclose == 1 && unregistered == 1);
            close(pair[0]); close(pair[1]); net_fd = -1;
        }
    }
    force_read_pause = 0;
}


static uint64_t get64(const uint8_t *p) { uint64_t n; memcpy(&n, p, 8); return n; }
static void write_cache(const void *p, size_t n)
{
    FILE *f = fopen(LAYOUT_CACHE_PATH, "w"); assert(f);
    assert(fwrite(p, 1, n, f) == n && !fclose(f));
}

static void direct_cases(void)
{
    scenario = OK; profile = profiles[0]; reset_fake();
    assert(firmware_select(0x13000000u, 0x10200000u, 4, 0) == 0x13000000u);
    assert(firmware_select(0, 0x07000000u, 4, 0) == 0x07000000u);
    assert(!firmware_select(0, 0x07000000u, 3, 0));
    assert(!firmware_select(0, 0x07000000u, 4, -1));
    static const struct { uint32_t fw; int shift; uint8_t size[8], rate_block[8]; } known[] = {
        {0x13000000u, 0, {0xe0,2,0,0,0,0,0,0}, {0xe0,0,0,0,0,0,0,0}},
        {0x13600000u, 8, {0xe8,2,0,0,0,0,0,0}, {0xe8,0,0,0,0,0,0,0}},
        {0x10200000u, -0x18, {0xc8,2,0,0,0,0,0,0}, {0xc8,0,0,0,0,0,0,0}},
        {0x07000000u, -0x20, {0xc0,2,0,0,0,0,0,0}, {0xc0,0,0,0,0,0,0,0}},
        {0x09600000u, -0x20, {0xc0,2,0,0,0,0,0,0}, {0xc0,0,0,0,0,0,0,0}},
    };
    for (unsigned i = 0; i < sizeof known / sizeof *known; i++) {
        assert(record_shift(known[i].fw) == known[i].shift);
        uint8_t record[RECORD_CAPACITY];
        assert(build_config(record, known[i].shift, 0x13c, &profile) == get64(known[i].size));
        assert(!memcmp(record, known[i].size, 8) && !memcmp(record + 0xb8, known[i].rate_block, 8));
        assert(get64(record + 8) == 0x28 && get64(record + 0x30) == 0x58);
        assert(get64(record + 0x38) == 0x18 && get64(record + 0x50) == 0x10 && get64(record + 0x88) == 0x30);
        assert(get64(record + 0x1e8 + known[i].shift) == 0xf8);
        assert(get64(record + 0x1f0 + known[i].shift) == 0x28);
        assert(get64(record + 0x218 + known[i].shift) == 0x88);
        assert(get64(record + 0x2a8 + known[i].shift) == 0x10);
        assert(cap_get32(record + 0x2a0 + known[i].shift) == 0x13c);
        assert(cap_get32(record + 0x94) == 300);
        if (known[i].shift >= 0) {
            assert(get64(record + 0xc0) == 0x20 && get64(record + 0xe0) == 0x20 && get64(record + 0x100) == 0x20);
            assert(get64(record + 0x120) == 0x18);
            assert(cap_get32(record + 0xc8) == 10000000 && cap_get32(record + 0xcc) == 10000000);
            assert(cap_get32(record + 0xd0) == 333666);
        } else {
            assert(!get64(record + 0xe0) && !get64(record + 0x100) && !get64(record + 0x120));
            size_t qp = known[i].shift == -0x20 ? 0xac : 0xc4;
            assert(cap_get32(record + qp) == 27 && cap_get32(record + qp + 4) == 31);
            assert(cap_get32(record + 0xcc) == 0 && cap_get32(record + 0xd0) == 0);
        }
    }
    assert(record_shift(0x133fffffu) == 0 && record_shift(0x13400000u) == 8 && record_shift(0x14000000u) == 0);
    uint8_t nal[0x1a8] = {0}, annexb[512]; size_t length = 0;
    put64(nal, 0, sizeof nal); put64(nal, 0x10, sizeof real_sps); memcpy(nal + 0x18, real_sps, sizeof real_sps);
    put64(nal, 0x98, 2); memcpy(nal + 0xa0, "\x68\xee", 2);
    put64(nal, 0x120, 2); memcpy(nal + 0x128, "\x06\x80", 2);
    assert(!headers_annexb(nal, sizeof nal, annexb, sizeof annexb, &length, 0));
    assert(length == sizeof real_sps + 16 && !memcmp(annexb + length - 6, "\0\0\0\1\x06\x80", 6));
    put64(nal, 0x10, 0x100000005ull);
    assert(headers_annexb(nal, sizeof nal, annexb, sizeof annexb, &length, 0));

    cache_save(-8); have_winner = 0; cache_load(); assert(have_winner && winner.shift == -8);
    firmware_sdk++; cache_load(); assert(!have_winner); firmware_sdk--;
    struct layout_cache hint = {firmware_sdk, 7}; write_cache(&hint, sizeof hint); cache_load(); assert(!have_winner);
    hint.shift = 8; write_cache(&hint, sizeof hint - 1); cache_load(); assert(!have_winner);
    uint8_t oversized[sizeof hint + 1] = {0}; memcpy(oversized, &hint, sizeof hint);
    write_cache(oversized, sizeof oversized); cache_load(); assert(!have_winner);
    unlink(LAYOUT_CACHE_PATH); assert(!symlink("missing-layout", LAYOUT_CACHE_PATH)); cache_load(); assert(!have_winner);
    unlink(LAYOUT_CACHE_PATH); assert(!mkdir(LAYOUT_CACHE_PATH, 0700)); cache_load(); assert(!have_winner); rmdir(LAYOUT_CACHE_PATH);
    assert(!mkfifo(LAYOUT_CACHE_PATH, 0600)); cache_load(); assert(!have_winner); unlink(LAYOUT_CACHE_PATH);

    const int cleanups[] = {STOP, CLOSE, TERMINATE, RA_REQUEST, RA_UNREGISTER};
    for (int failure = -1; failure < 5; failure++) {
        for (int positive = 0; positive < 2; positive++) {
            reset_fake(); scenario = OK;
            cleanup_function = failure < 0 ? -1 : cleanups[failure]; cleanup_error = positive ? 1 : -1;
            arbitrator_running = 1;
            struct capture c = {.video = video_handle, .started = 1, .opened = 1, .initialized = 1,
                                .requested = 1, .registered = 1, .output_mode = 0x30};
            cleanup(&c);
            const unsigned expected[] = {STOP, CLOSE, MODE, TERMINATE, RA_REQUEST, RA_UNREGISTER};
            assert(trace_count == sizeof expected / sizeof *expected && !memcmp(trace, expected, sizeof expected));
            assert(c.cleanup_failed == (failure >= 0 && (!positive || cleanups[failure] == RA_UNREGISTER)));
        }
    }
    // Primary may retry busy; discovery candidates each get one clean session.
    for (unsigned test = 0; test < 6; test++) {
        reset_fake(); scenario = OK; profile = profiles[0]; net_fd = -1;
        net_dead = stop_requested = quit = 0; inbox_len = 0;
        memset(&segment, 0, sizeof segment);
        layout_test = 1; accept_shift = 8;
        if (test == 1) { cache_save(-8); accept_shift = -0x18; }
        if (test == 2) accept_shift = 100;
        if (test == 3) { accept_shift = 100; open_result = (int32_t)CAPTURE_STUCK; }
        if (test == 4) { layout_test = 2; start_result = (int32_t)START_LAYOUT_ERROR; }
        if (test == 5) { layout_test = 0; busy_left = 2; }
        struct capture c = {.startup_deadline = now_ms() + 100000};
        uint32_t mode = 0;
        int rc = open_layout(&c, &profile, 0, annexb, &length, &mode);
        if (test == 2 || test == 3) assert(rc);
        else assert(!rc && c.started && opened_shift == attempted_shifts[attempted_count - 1]);
        if (test == 4) assert(calls[START] == 2 && vclose == 1 && !vstop);
        if (test == 0 || test == 4) {
            assert(attempted_count == 2 && attempted_shifts[0] == 0 && attempted_shifts[1] == 8);
            assert(calls[TERMINATE] == 1 && unregistered == 1 && sessions == 2);
        }
        if (test == 1) {
            const int order[] = {-8, 0, 8, -0x18};
            assert(attempted_count == 4 && !memcmp(attempted_shifts, order, sizeof order));
            assert(opened_shift == -0x18 && opened_by_discovery && winner.shift == -8); // saved only after a picture
        }
        if (test == 2) assert(attempted_count == 12 && layout_attempts == 12);
        if (test == 3) assert(attempted_count == 1 && sessions == 1);
        if (test == 5) assert(attempted_count == 3 && layout_attempts == 1);
        cleanup(&c); assert(!c.cleanup_failed);
        assert(arbitrator_stops == arbitrator_starts && unregistered == sessions);
    }
    // Invalid headers and an unrelated later Open error do not accept a discovered layout.
    reset_fake(); scenario = OK; profile = profiles[0]; net_fd = -1;
    net_dead = stop_requested = quit = 0; inbox_len = 0;
    memset(&segment, 0, sizeof segment);
    layout_test = 3; accept_shift = -0x20;
    struct capture discovered = {.startup_deadline = now_ms() + 100000}; uint32_t discovered_mode = 0;
    assert(!open_layout(&discovered, &profile, 0, annexb, &length, &discovered_mode));
    const int header_order[] = {0, 8, -0x18, -0x20};
    assert(attempted_count == 4 && !memcmp(attempted_shifts, header_order, sizeof header_order));
    assert(opened_shift == -0x20 && sessions == 4 && calls[TERMINATE] == 3 && vstop == 1);
    cleanup(&discovered); assert(!discovered.cleanup_failed);
    // Cancellation, revocation and the startup deadline stop discovery immediately.
    for (int action = 1; action <= 4; action++) {
        reset_fake(); scenario = OK; profile = profiles[0]; net_fd = -1;
        net_dead = stop_requested = quit = 0; inbox_len = 0;
        memset(&segment, 0, sizeof segment);
        layout_test = 1; accept_shift = 100; cancel_open = action;
        struct capture c = {.startup_deadline = now_ms() + 100000}; uint32_t mode = 0;
        assert(open_layout(&c, &profile, 0, annexb, &length, &mode));
        assert(attempted_count == 2 && sessions == 2);
        cleanup(&c); assert(!c.cleanup_failed && unregistered == 2);
    }
    // Every teardown stage reports failure through the same public session result.
    for (unsigned i = 0; i < sizeof cleanups / sizeof *cleanups; i++) {
        reset_fake(); scenario = OK; profile = profiles[0];
        cleanup_function = cleanups[i]; cleanup_error = -1;
        force_read_pause = 1; forced_pause_mode = 0;
        int pair[2]; assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
        net_fd = pair[0]; net_dead = stop_requested = key_requested = quit = 0; inbox_len = 0;
        struct recovery_window w = {0};
        assert(capture_session(&profile, &w, 0) == SESS_FAILED);
        assert(!segment.cleanup_ok && !strcmp(segment.why, "Capture cleanup failed."));
        close(pair[0]); close(pair[1]); net_fd = -1;
    }
    // Revocation cannot bypass an exhausted recovery budget.
    reset_fake(); scenario = REVOKE_STREAM; profile = profiles[0];
    int pair[2]; assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    net_fd = pair[0]; net_dead = stop_requested = key_requested = quit = 0; inbox_len = 0;
    struct recovery_window full = {0};
    for (int i = 0; i < RECOVERY_MAX; i++) recovery_record(&full, now_ms());
    assert(capture_session(&profile, &full, 0) == SESS_FAILED);
    assert(segment.frames == 2 && !segment.paused_display && strstr(segment.why, "revoked"));
    close(pair[0]); close(pair[1]); net_fd = -1;
    reset_fake(); scenario = OK; profile = profiles[0];
}

static atomic_int send_started;
static void *stalled_send(void *unused)
{
    (void)unused;
    static const uint8_t bytes[4096];
    atomic_store(&send_started, 1);
    return (void *)(intptr_t)net_send_raw(bytes, sizeof bytes);
}

static void send_cancel_case(void)
{
    int pair[2]; assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    int small = 4096; assert(!setsockopt(pair[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof small));
    static const uint8_t bytes[16384];
    while (send(pair[0], bytes, sizeof bytes, MSG_DONTWAIT | MSG_NOSIGNAL) > 0) {}
    assert(errno == EAGAIN || errno == EWOULDBLOCK);
    net_fd = pair[0]; net_dead = stop_requested = key_requested = quit = 0;
    atomic_store(&send_started, 0);
    pthread_t thread; assert(!pthread_create(&thread, NULL, stalled_send, NULL));
    wait_atomic(&send_started); usleep(10000);
    uint64_t at = now_ms(); quit = 1;
    void *result; assert(!pthread_join(thread, &result));
    assert((intptr_t)result == -1 && net_dead && now_ms() - at < 500);
    close(pair[0]); close(pair[1]); net_fd = -1; quit = net_dead = 0;
}

static void startup_error_cases(void)
{
    for (unsigned test = 0; test < 3; test++) {
        scenario = OK; reset_fake(); profile = profiles[0];
        net_fd = -1; net_dead = stop_requested = key_requested = quit = 0; inbox_len = 0;
        memset(&segment, 0, sizeof segment);
        struct capture c = {.startup_deadline = now_ms() + (test ? 20000u : 0u)};
        if (test == 1) expire_before_open = 1;
        if (test == 2) { busy_left = 1; fail_busy_mode = 1; }
        struct stat before; assert(!stat(LOG_PATH, &before));
        uint32_t mode = 0; uint8_t annexb[512]; size_t length = 0;
        assert(open_layout(&c, &profile, 0, annexb, &length, &mode));
        assert(!strcmp(segment.why, test == 2 ? "The display mode could not be checked." : "The encoder did not open in time. Try again."));
        assert(calls[OPEN_VIDEO] == (test == 2 ? 1u : 0u));
        FILE *file = fopen(LOG_PATH, "r"); assert(file && !fseeko(file, before.st_size, SEEK_SET));
        char line[600];
        while (fgets(line, sizeof line, file)) assert(!strstr(line, "layout: no shift worked"));
        fclose(file);
        cleanup(&c); assert(!c.cleanup_failed);
    }
    scenario = OK; reset_fake();
}

static void stop_race_cases(void)
{
    for (unsigned outcome = 0; outcome < 3; outcome++) {
        for (int stop = 1; stop <= 3; stop++) {
            reset_fake(); profile = profiles[0];
            scenario = outcome == 0 ? MODE_ZERO : outcome == 1 ? RECOVER_OK : RECOVER_BAD_CLEANUP;
            session_stop_race = stop;
            struct seen seen; int rc;
            run_helper(&profile, &seen, &rc, 1, 1);
            if (outcome < 2) assert(!rc && segment.cleanup_ok && !seen.states[CAP_ERROR]);
            else {
                assert(rc == 1 && !segment.cleanup_ok && !strcmp(segment.why, "Capture cleanup failed."));
                // A quit must not hide a failed cleanup from the core: the final error still goes out.
                if (stop == 1) assert(seen.states[CAP_ERROR] == 1 && strstr(seen.error, "cleanup failed"));
            }
            assert(atomic_load(&watchdog_stop));
        }
    }
    scenario = OK; reset_fake();
}

static void busy_cases(void)
{
    scenario = OK; profile = profiles[0]; reset_fake();
    const uint32_t firmwares[] = {0x13000000u, 0x13000007u, 0x10200000u, 0x10200009u, 0x13600000u};
    for (unsigned i = 0; i < sizeof firmwares / sizeof *firmwares; i++) {
        firmware_sdk = firmwares[i];
        assert(measured_layout() == (i < 4));
        assert(layout_error(OPEN_BUSY, 0) == (i == 4));
        assert(layout_error(0x81950001u, 0) && layout_error(0x80c70010u, 0));
        assert(layout_error(START_LAYOUT_ERROR, 1) && !layout_error(OPEN_BUSY, 1));
    }
    for (unsigned resolution = 0; resolution < 2; resolution++) {
        for (unsigned outcome = 0; outcome < 4; outcome++) {
            scenario = OK; reset_fake(); profile = profiles[resolution ? 2 : 0];
            firmware_sdk = outcome == 2 ? 0x13600007u : 0x13000009u;
            net_fd = -1; net_dead = stop_requested = key_requested = quit = 0; inbox_len = 0;
            memset(&segment, 0, sizeof segment);
            busy_for_ms = outcome ? 100000 : 1000;
            busy_step_ms = outcome == 3 ? 100 : 200;
            struct capture c = {.startup_deadline = now_ms() + (outcome == 3 ? 700u : 20000u)};
            uint32_t mode = 0; uint8_t annexb[512]; size_t length = 0;
            struct stat log_before; assert(!stat(LOG_PATH, &log_before));
            int rc = open_layout(&c, &profile, 0, annexb, &length, &mode);
            uint64_t busy_elapsed = now_ms() - busy_started_ms;
            FILE *log = fopen(LOG_PATH, "r"); assert(log && !fseeko(log, log_before.st_size, SEEK_SET));
            char line[600]; unsigned summaries = 0, retries = 0; unsigned long long elapsed = 0;
            while (fgets(line, sizeof line, log)) {
                char *summary = strstr(line, "OpenVideo busy: ");
                if (summary) {
                    assert(sscanf(summary, "OpenVideo busy: %u retries in %llu ms", &retries, &elapsed) == 2);
                    summaries++;
                }
            }
            fclose(log); assert(summaries == 1);
            assert(retries == calls[OPEN_VIDEO] - (outcome == 2 ? 2u : 1u));
            if (!outcome) {
                assert(!rc && c.started && layout_attempts == 1 && sessions == 1);
                assert(busy_elapsed >= 1000 && busy_elapsed < 1000 + busy_step_ms + 100);
                assert(!opened_by_discovery && opened_shift == 0);
            } else if (outcome == 1 || outcome == 3) {
                assert(rc && !strcmp(segment.why, "The console's encoder is busy. Try again."));
                assert(layout_attempts == 1 && sessions == 1 && !calls[START]);
                if (outcome == 1) {
                    assert(busy_elapsed >= OPEN_BUSY_MS && busy_elapsed < OPEN_BUSY_MS + busy_step_ms + 100);
                    assert(last_open_ms - busy_started_ms < OPEN_BUSY_MS && elapsed >= OPEN_BUSY_MS);
                }
                else {
                    assert(last_open_ms < c.startup_deadline);
                    assert(now_ms() >= c.startup_deadline && now_ms() < c.startup_deadline + busy_step_ms + 100);
                    assert(busy_elapsed < OPEN_BUSY_MS);
                }
            } else {
                assert(!rc && c.started && layout_attempts == 2 && sessions == 2);
                assert(opened_by_discovery && opened_shift == 0);
                assert(attempted_count == calls[OPEN_VIDEO] && attempted_count > 2);
                assert(attempted_shifts[0] == 8 && attempted_shifts[attempted_count - 1] == 0);
                assert(calls[TERMINATE] == 1 && unregistered == 1);
            }
            cleanup(&c); assert(!c.cleanup_failed);
        }
    }
    // Masking includes measured 10.20 patch versions when reporting contention.
    scenario = OK; reset_fake(); profile = profiles[0]; firmware_sdk = 0x10200009u;
    net_fd = -1; net_dead = stop_requested = key_requested = quit = 0; inbox_len = 0;
    memset(&segment, 0, sizeof segment);
    busy_for_ms = 100000; busy_step_ms = 500;
    struct capture c = {.startup_deadline = now_ms() + 20000};
    uint32_t mode = 0; uint8_t annexb[512]; size_t length = 0;
    assert(open_layout(&c, &profile, 0, annexb, &length, &mode));
    assert(layout_attempts == 1 && sessions == 1 && !strcmp(segment.why, "The console's encoder is busy. Try again."));
    cleanup(&c); assert(!c.cleanup_failed);
    scenario = OK; reset_fake();
}

static void pause_ownership_cases(void)
{
    struct stat log_start; assert(!stat(LOG_PATH, &log_start));
    // A display pause wins over revocation, even without frames or recovery capacity.
    for (unsigned mode = 0; mode < 2; mode++) {
        for (unsigned delivered = 0; delivered < 2; delivered++) {
            scenario = OK; profile = profiles[0]; reset_fake();
            forced_pause_mode = mode ? 0x40 : 0;
            pause_race = 1; pause_after_reads = delivered ? 2 : 0;
            int pair[2]; assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
            net_fd = pair[0]; net_dead = stop_requested = key_requested = quit = 0; inbox_len = 0;
            struct recovery_window full = {0};
            for (int i = 0; i < RECOVERY_MAX; i++) recovery_record(&full, now_ms());
            struct recovery_window before = full;
            assert(capture_session(&profile, &full, 0) == SESS_PAUSED);
            assert(segment.paused_display && segment.stable_mode == forced_pause_mode);
            assert((segment.frames > 0) == (delivered != 0));
            assert(!memcmp(&full, &before, sizeof full) && arbitrator_stops == 1 && unregistered == 1);
            // Re-entry remains paused without RA; a request during the pause would be refused.
            pause_race = 0; pause_gate = 1; pause_samples = 0; stop_after_reads = 3;
            assert(capture_session(&profile, &full, 1) == SESS_STOPPED);
            assert(pause_samples >= 8 && sessions == 2 && arbitrator_starts == 2);
            assert(!memcmp(&full, &before, sizeof full));
            close(pair[0]); close(pair[1]); net_fd = -1;
        }
    }
    // A later sample must not overwrite an already classified pause or measured stable mode.
    for (int preserve = 1; preserve <= 3; preserve++) {
        scenario = OK; profile = profiles[0]; reset_fake();
        pause_race = 1; forced_pause_mode = preserve == 3 ? 0x13c : 0x40; preserve_stable = preserve;
        int pair[2]; assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
        net_fd = pair[0]; net_dead = stop_requested = key_requested = quit = 0; inbox_len = 0;
        struct recovery_window w = {0};
        assert(capture_session(&profile, &w, 0) == SESS_PAUSED);
        assert(segment.stable_mode == (preserve == 2 ? 0x13cu : 0u));
        close(pair[0]); close(pair[1]); net_fd = -1;
    }
    // Busy retries use the freshly sampled mode for PROFILE and HDMI diagnostics.
    scenario = OK; profile = profiles[0]; reset_fake();
    busy_left = 1; busy_mode = 0x13c; stop_after_reads = 3;
    int pair[2]; assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    net_fd = pair[0]; net_dead = stop_requested = key_requested = quit = 0; inbox_len = 0;
    struct recovery_window w = {0};
    assert(capture_session(&profile, &w, 0) == SESS_STOPPED);
    assert(calls[OPEN_VIDEO] == 2 && opened_mode == 0x13c && segment.initial_mode == 0x13c);
    const unsigned opening[] = {INITIALIZE, MODE, MODE, MODE, RA_LIST, RA_REGISTER, RA_REQUEST, OPEN_VIDEO};
    assert(trace_count >= sizeof opening / sizeof *opening && !memcmp(trace, opening, sizeof opening));
    uint8_t wire[1024]; ssize_t n = recv(pair[1], wire, sizeof wire, MSG_DONTWAIT); assert(n > 0);
    cap_header header; assert(!cap_parse_header(wire, &header) && header.type == CAP_PROFILE && header.len == 16);
    assert(cap_get32(wire + CAP_HEADER_BYTES + 12) == 0x13c);
    close(pair[0]); close(pair[1]); net_fd = -1;
    FILE *f = fopen(LOG_PATH, "r"); assert(f); char line[600]; int found = 0;
    while (fgets(line, sizeof line, f)) if (strstr(line, "HDMI mode before=0x13c after=0x13c")) found = 1;
    fclose(f); assert(found);
    // A busy retry that observes a blocked mode releases RA instead of waiting with it held.
    scenario = OK; reset_fake(); busy_left = 1; busy_mode = 0x40;
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    net_fd = pair[0]; net_dead = stop_requested = key_requested = quit = 0; inbox_len = 0;
    assert(capture_session(&profile, &w, 0) == SESS_PAUSED);
    assert(!segment.frames && calls[OPEN_VIDEO] == 1 && arbitrator_stops == 1 && unregistered == 1);
    close(pair[0]); close(pair[1]); net_fd = -1;
    f = fopen(LOG_PATH, "r"); assert(f && !fseeko(f, log_start.st_size, SEEK_SET));
    while (fgets(line, sizeof line, f)) assert(!strstr(line, "output mode query missed"));
    fclose(f);
    scenario = OK; reset_fake();
}

static void hevc_cases(void)
{
    uint8_t cfg[RECORD_CAPACITY], avc[RECORD_CAPACITY], blob[0x1a8] = {0}, out[512];
    size_t n = 0;
    scenario = OK; reset_fake();
    for (unsigned k = 0; k < 4; k++) {
        profile = profiles[k];
        build_config(avc, 0, 0x30, &profile);
        profile.h265 = 1;
        build_config(cfg, 0, 0x30, &profile);
        assert(cap_get32(cfg + 0x24) == 1 && !cap_get32(cfg + 0x20));
        assert(cap_get32(cfg + 0x10c) == (k < 2 ? 0x40000u : 0x60000u));
        assert(cap_get32(cfg + 0x44) == 1 && cap_get32(cfg + 0x48) == 1);
        assert(cfg[0x58] == 1 && cap_get32(cfg + 0x5c) == 9 && get64(cfg + 0x60) == 0x18);
        assert(cfg[0x68] == 1 && cap_get32(cfg + 0x98) == 1);
        assert(cap_get32(cfg + 0xd4) == 35 && cap_get32(cfg + 0xd8) == 0x33);
        assert(cfg[0x108] == 1 && cfg[0x128] == 1 && cap_get32(cfg + 0x12c) == 0x19);
        assert(get64(cfg + 0x188) == 0x10 && cfg[0x190] == 1 && cap_get32(cfg + 0x194) == 1);
        for (unsigned j = 0x220; j < 0x2a0; j++) assert(cfg[j] == 0xff);
        assert(get64(cfg + 0x2b8) == 0x10 && cap_get32(cfg + 0x2c0) == 1 && cap_get32(cfg + 0x2c4) == 0x6e);
        const uint32_t fw[] = {0, 0x10200000, 0x12900000, 0x13400000, 0x13600000, 0x14000000};
        for (unsigned j = 0; j < sizeof fw / sizeof *fw; j++) {
            firmware_sdk = fw[j];
            assert(!cap_hardware_h265(firmware_sdk));
            int shift = record_shift(firmware_sdk);
            profile.h265 = 0; build_config(avc, shift, 0x30, &profile);
            profile.h265 = 1; build_config(cfg, shift, 0x30, &profile);
            assert(!memcmp(cfg, avc, sizeof cfg));
        }
        firmware_sdk = 0x13000009;
        assert(cap_hardware_h265(firmware_sdk));
    }
    for (unsigned i = 0; i < 3; i++) {
        size_t off = (size_t[]){0x120, 0x10, 0x98}[i];
        put64(blob, off, 2); blob[off + 8] = (uint8_t)((32 + i) << 1); blob[off + 9] = 1;
    }
    assert(!headers_annexb(blob, sizeof blob, out, sizeof out, &n, 1) && n == 18);
    for (unsigned i = 0; i < 3; i++) {
        assert(!memcmp(out + i * 6, "\0\0\0\1", 4));
        assert(out[i * 6 + 4] == (32 + i) * 2 && out[i * 6 + 5] == 1);
    }
    for (unsigned i = 0; i < 3; i++) {
        size_t off = (size_t[]){0x120, 0x10, 0x98}[i];
        const uint64_t bad[] = {0, 1, 129, 0x100000002ull};
        for (unsigned j = 0; j < sizeof bad / sizeof *bad; j++) {
            put64(blob, off, bad[j]); assert(headers_annexb(blob, sizeof blob, out, sizeof out, &n, 1));
        }
        put64(blob, off, 2);
        blob[off + 8] ^= 2; assert(headers_annexb(blob, sizeof blob, out, sizeof out, &n, 1)); blob[off + 8] ^= 2;
        blob[off + 8] |= 0x80; assert(headers_annexb(blob, sizeof blob, out, sizeof out, &n, 1)); blob[off + 8] &= 0x7f;
        blob[off + 8] |= 1; assert(headers_annexb(blob, sizeof blob, out, sizeof out, &n, 1)); blob[off + 8] &= 0xfe;
        for (unsigned bit = 3; bit < 8; bit++) {
            blob[off + 9] = (uint8_t)(1 | (1u << bit));
            assert(headers_annexb(blob, sizeof blob, out, sizeof out, &n, 1));
        }
        blob[off + 9] = 0; assert(headers_annexb(blob, sizeof blob, out, sizeof out, &n, 1)); blob[off + 9] = 1;
    }
    assert(headers_annexb(blob, sizeof blob - 1, out, sizeof out, &n, 1));
    assert(headers_annexb(blob, sizeof blob, out, 17, &n, 1));
    for (unsigned t = 0; t < 64; t++) {
        uint8_t au[] = {0, 0, 0, 1, (uint8_t)(t << 1), 1};
        assert(cap_video_key(au, sizeof au, 1) == (t >= 19 && t <= 21));
        assert(!cap_video_key(au, sizeof au - 1, 1));
        assert(cap_video_key(au + 1, sizeof au - 1, 1) == (t >= 19 && t <= 21));
        au[5] = 0;
        assert(!cap_video_key(au, sizeof au, 1)); // 26 00: invalid temporal ID
        au[5] = 1; au[4] |= 0x80;
        assert(!cap_video_key(au, sizeof au, 1)); // A6 01: forbidden bit
        au[4] &= 0x7f; au[4] |= 1;
        assert(!cap_video_key(au, sizeof au, 1)); // high layer-ID bit
        au[4] &= 0xfe;
        for (unsigned bit = 3; bit < 8; bit++) {
            au[5] = (uint8_t)(1 | (1u << bit));
            assert(!cap_video_key(au, sizeof au, 1)); // remaining layer-ID bits
        }
    }
    // Full helper lifecycle, including each exit after a successful reserve. Cached AVC
    // layout deliberately differs: HEVC must open shift 0 and preserve its bytes.
    const enum scenario modes[] = {OK, VIDEO_OPEN_FAIL, VIDEO_START_FAIL, BAD_HEADERS, CLOSE_FAIL,
                                   STOP_SETUP, EOF_SETUP, STOP_HEADERS, VIDEO_OVERSIZE};
    for (unsigned i = 0; i < sizeof modes / sizeof *modes; i++) {
        reset_fake(); scenario = modes[i]; profile = profiles[0]; profile.h265 = 1; big_idr = 1;
        cache_save(-8); struct layout_cache saved = winner;
        cache_accesses = 0;
        struct seen seen; int rc;
        run_helper(&profile, &seen, &rc, 1, 1);
        assert(!cache_accesses);
        assert(calls[RESERVE_MEMORY] == 1 && calls[FREE_MEMORY] == 1 && !calls[READ_VIDEO]);
        assert(attempted_count == 1 && attempted_shifts[0] == 0);
        if (!i) assert(!rc && seen.keys == seen.videos && seen.videos >= 8 && seen.headers_len == 18);
        else if (i < 4) assert(rc && !strcmp(seen.error, CAP_HEVC_ERROR));
        else if (i >= 5 && i <= 7) assert(!rc);
        else assert(rc);
        FILE *f = fopen(LAYOUT_CACHE_PATH, "rb"); struct layout_cache disk;
        assert(f && fread(&disk, sizeof disk, 1, f) == 1 && !fclose(f) && !memcmp(&saved, &disk, sizeof disk));
        unsigned close_at = 0, free_at = 0, term_at = 0;
        for (unsigned j = 0; j < trace_count; j++) {
            if (trace[j] == CLOSE) close_at = j;
            if (trace[j] == FREE_MEMORY) free_at = j;
            if (trace[j] == TERMINATE) term_at = j;
        }
        assert(free_at < term_at && (i == 1 || close_at < free_at));
    }
    // Missing exports, reservation failure, and free failure cannot discover/fallback.
    for (int failure = 0; failure < 5; failure++) {
        reset_fake(); scenario = OK; profile = profiles[0]; profile.h265 = 1;
        if (failure == 0) avcap.read2 = NULL;
        if (failure == 1) avcap.free_memory = NULL;
        if (failure == 2) avcap.reserve_memory = NULL;
        if (failure == 3) reserve_result = -1;
        if (failure == 4) { cleanup_function = FREE_MEMORY; cleanup_error = -1; }
        struct seen seen; int rc; run_helper(&profile, &seen, &rc, 1, 1);
        assert(rc && seen.states[CAP_ERROR] && !calls[READ_VIDEO]);
        assert(calls[FREE_MEMORY] == (unsigned)(failure == 4));
        if (failure < 4) assert(!calls[OPEN_VIDEO] && !strcmp(seen.error, CAP_HEVC_ERROR));
        else assert(calls[TERMINATE] == 1);
    }
    const uint32_t unsupported[] = {0, 0x10200009u, 0x13600000u, 0x14000000u};
    for (unsigned i = 0; i < sizeof unsupported / sizeof *unsupported; i++) {
        reset_fake(); scenario = OK; profile = profiles[0]; profile.h265 = 1;
        firmware_sdk = unsupported[i];
        cache_accesses = 0;
        struct seen seen; int rc; run_helper(&profile, &seen, &rc, 1, 1);
        assert(rc && seen.states[CAP_ERROR] == 1 && !strcmp(seen.error, CAP_HEVC_ERROR));
        assert(!seen.videos && !sessions && !cache_accesses);
        for (unsigned j = 0; j < FUNCTION_COUNT; j++) assert(!calls[j]);
    }
    reset_fake(); profile = profiles[0];
}

int main(void)
{
    char dir[] = "/tmp/capture-helper-XXXXXX";
    assert(mkdtemp(dir) && !chdir(dir));
    FILE *initial_log = fopen(LOG_PATH, "w"); assert(initial_log && !fclose(initial_log));
    direct_cases();
    hevc_cases();
    busy_cases();
    startup_error_cases();
    pause_ownership_cases();
    send_cancel_case();
    stop_race_cases();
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
    log_cases();
    command_cases();
    first_read_pause_cases();
    int cases = 0;

    // Every profile: selector/fps/bitrate reach OpenVideo; headers and profile arrive before
    // the first IDR, keyframe request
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
        FILE *evidence = fopen(LOG_PATH, "r"); assert(evidence);
        char line[600]; int idr_log = 0, warning = 0;
        while (fgets(line, sizeof line, evidence)) {
            idr_log |= strstr(line, "first idr: 6 bytes") != NULL;
            warning |= strstr(line, "picture may be black; send this log") != NULL;
        }
        fclose(evidence); assert(idr_log && warning);
        assert(!have_winner); // a 6-byte "picture" never becomes the remembered layout
        assert(arbitrator_starts == 1 && arbitrator_stops == 1);
        assert(vstop == 1 && vclose == 1 && calls[RA_UNREGISTER] == 1 && calls[TERMINATE] == 1);
        assert(sessions == 1 && unregistered == 1);
        cases++;
    }
    {   // A real first picture saves the layout that opened it.
        profile = profiles[0]; reset_fake(); scenario = OK; big_idr = 1;
        struct seen s; int rc;
        run_helper(&profile, &s, &rc, 1, 1);
        assert(rc == 0 && s.states[CAP_LIVE] == 1);
        have_winner = 0; cache_load(); assert(have_winner && winner.shift == record_shift(firmware_sdk));
        big_idr = 0; cases++;
    }

    for (scenario = VIDEO_OPEN_FAIL; scenario < SCENARIO_COUNT; scenario++) {
        profile = profiles[0];
        if (scenario == BAD_PROFILE) profile.width = 1920; // selector 3 with 1080p dimensions
        reset_fake();
        struct seen s; int rc;
        run_helper(&profile, &s, &rc, 1, 1);
        const int ends_ok = scenario == CLEANUP_MODE_QUERY_FAIL || scenario == CORE_CLOSES || scenario == MODE_OTHER || scenario == MODE_ZERO || scenario == STOP_SETUP || scenario == EOF_SETUP || scenario == STOP_HEADERS || scenario == STOP_ATTACH || scenario == EOF_ATTACH ||
                             scenario == STOP_MODE || scenario == EOF_MODE || scenario == MODE_QUERY_ONCE || scenario == MODE_120HZ || scenario == MODE_120HZ_STOP || scenario == MODE_TRANSITION || scenario == MODE_CHANGED || scenario == MODE_CHANGED_ZERO_PAUSE;
        if (scenario == BAD_PROFILE) {
            assert(rc == 1 && sessions == 0 && s.states[CAP_ERROR] == 1);
            cases++;
            continue;
        }
        assert(s.hello);
        assert((rc == 0) == ends_ok);
        if (scenario == CLEANUP_MODE_QUERY_FAIL) {
            assert(segment.cleanup_ok && !s.states[CAP_ERROR]);
            assert(vstop == 1 && vclose == 1 && unregistered == 1);
        }
        const int paused_reopen = scenario == MODE_CHANGED || scenario == MODE_CHANGED_ZERO_PAUSE || scenario == MODE_ZERO;
        const unsigned expected_att = scenario == CALLBACK_FAIL || scenario == MODE_120HZ_STOP || scenario == STOP_MODE || scenario == EOF_MODE ? 0u : paused_reopen ? 2u : 1u;
        assert(sessions == expected_att && unregistered == expected_att);
        if (scenario == STOP_ATTACH || scenario == EOF_ATTACH || scenario == STOP_MODE || scenario == EOF_MODE) {
            assert(rc == 0 && !s.videos && !calls[OPEN_VIDEO] && !vclose);
            assert(calls[TERMINATE] == 1);
            cases++; continue;
        }
        assert(calls[TERMINATE] == (paused_reopen ? 2u : 1u));
        assert(calls[RA_UNREGISTER] == expected_att);
        if (!ends_ok) assert(s.states[CAP_ERROR] == 1 && s.error[0]); // the core is told why
        if (scenario == CLOSE_FAIL) assert(!strcmp(s.error, "Capture cleanup failed."));
        if (scenario == CORE_CLOSES) assert(s.states[CAP_LIVE] == 1 && !s.states[CAP_ERROR] && s.videos >= 8 && vstop == 1 && vclose == 1);
        if (scenario == STOP_SETUP || scenario == EOF_SETUP || scenario == STOP_HEADERS || scenario == SLOW_SETUP)
            assert(!s.states[CAP_LIVE] && !s.videos && vstop == 1 && vclose == 1);
        if (paused_reopen) {
            assert(rc == 0 && s.states[CAP_RECOVERING] >= 1 && s.paused_states >= 1 && s.states[CAP_LIVE] == 2 && !s.states[CAP_ERROR]);
            assert(calls[OPEN_VIDEO] == 2 && vstop == 2 && vclose == 2 && s.frames_after_recovering >= 3 && s.profile_mode == 0x30);
            if (scenario == MODE_CHANGED_ZERO_PAUSE) assert(pause_trans_samples >= 6);
        }
        if (scenario == MODE_QUERY_FAIL) assert(strstr(s.error, "could not be checked"));
        if (scenario == MODE_QUERY_ONCE) assert(rc == 0 && s.videos >= 8);
        if (scenario == MODE_OTHER) assert(rc == 0 && s.videos >= 8 && !s.states[CAP_ERROR]);
        if (scenario == VIDEO_OPEN_FAIL) assert(vclose == 0 && calls[OPEN_VIDEO] == 1);
        if (scenario == VIDEO_START_FAIL) assert(vstop == 0 && vclose == 1);
        if (scenario == MODE_120HZ || scenario == MODE_TRANSITION) {
            assert(rc == 0 && s.states[CAP_RECOVERING] >= 1 && s.paused_states >= 1 && s.states[CAP_LIVE] == 1 && !s.states[CAP_ERROR]);
            assert(calls[OPEN_VIDEO] == 1 && s.profile_mode == 0x30 && s.videos >= 8);
        }
        if (scenario == MODE_120HZ_STOP)
            assert(rc == 0 && s.states[CAP_RECOVERING] >= 1 && s.paused_states >= 1 && !s.states[CAP_LIVE] && !s.states[CAP_ERROR] && !calls[OPEN_VIDEO] && !s.videos);
        if (scenario == READ_NOTHING_START) assert(!s.videos && !s.states[CAP_RECOVERING] && sessions == 1);
        if (scenario == NO_IDR) assert(s.videos == 0 && !s.states[CAP_LIVE] && calls[KEYFRAME] >= 2);
        if (scenario == BAD_HEADERS) assert(s.headers == 0 && s.videos == 0);
        if (scenario == VIDEO_OVERSIZE) assert(sessions == 1 && s.videos == 0);
        if (scenario == CLOSE_FAIL) assert(s.states[CAP_ERROR] == 1 && strstr(s.error, "cleanup failed"));
        cases++;
    }

    // One empty read continues in the same session without recovery.
    {
        scenario = READ_NOTHING_ONCE; profile = profiles[0]; reset_fake();
        struct seen s; int rc;
        run_helper(&profile, &s, &rc, 1, 1);
        assert(rc == 0 && s.videos >= 8 && !s.states[CAP_ERROR] && !s.states[CAP_RECOVERING]);
        assert(sessions == 1 && vstop == 1 && vclose == 1);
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
        assert(sessions == expected && unregistered == expected && calls[OPEN_VIDEO] == expected);
        assert(calls[TERMINATE] == expected);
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
            if (scenario == RECOVER_BAD_CLEANUP || scenario == RECOVER_UNKNOWN_ERROR)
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
    // acquired, nothing touched.
    scenario = OK; profile = profiles[0]; reset_fake();
    {
        struct seen s; int rc;
        run_helper(&profile, &s, &rc, 0, 1);
        assert(rc == 1 && sessions == 0 && !s.hello);
        reset_fake();
        uint64_t before = now_ms();
        run_helper(&profile, &s, &rc, 1, 0);
        assert(rc == 1 && sessions == 0 && s.hello);
        assert(now_ms() - before >= START_WAIT_MS && now_ms() - before < START_WAIT_MS + 1000);
        for (unsigned i = 0; i < FUNCTION_COUNT; i++) assert(!calls[i]);
        cases += 2;
    }
    const enum scenario resources[] = {RA_TIMEOUT, RA_REFUSED, RA_REVOKED, RA_RUNNING_FAIL, RA_LIST_FAIL, INIT_FAIL, REVOKE_STREAM, REVOKE_MODE, REVOKE_KEY};
    for (unsigned i = 0; i < sizeof resources / sizeof *resources; i++) {
        scenario = resources[i]; profile = profiles[0]; reset_fake();
        struct seen s; int rc;
        run_helper(&profile, &s, &rc, 1, 1);
        if (scenario == REVOKE_STREAM || scenario == REVOKE_MODE || scenario == REVOKE_KEY) {
            assert(!rc && sessions == 2 && s.headers == 2 && s.states[CAP_RECOVERING] && s.frames_after_recovering >= 3);
        } else {
            assert(rc == 1 && s.states[CAP_ERROR] && !s.videos && !calls[OPEN_VIDEO]);
            assert(calls[INITIALIZE] == 1 && calls[TERMINATE] == (unsigned)(scenario != INIT_FAIL));
        }
        cases++;
    }
    cases += watchdog_cases();
    unlink(LAYOUT_CACHE_PATH); unlink(LAYOUT_CACHE_PATH ".tmp");
    unlink(CONN_FILE); unlink(LOCK_PATH); unlink(LOG_PATH);
    unlink(LOG_PREV_PATH); unlink(LOG_PATH ".lock");
    assert(!chdir("/") && !rmdir(dir));
    printf("PASS: %d helper lifecycle/recovery cases (4 profiles, failures, recovery, mode guard); no hardware calls performed\n", cases);
    return 0;
}
