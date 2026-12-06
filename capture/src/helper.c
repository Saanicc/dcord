// SPDX-License-Identifier: GPL-3.0-only
// dcord-capture.elf: the wireless Go Live backend's helper. It borrows the console's own
// hardware H.264 encoder (Avcap2) through calls made inside SceRemotePlay, with the sequence
// the PoC (ps5-encoder-poc, tools/encoder-probe/capture_record.c) proved on the console, and
// sends the video over a loopback socket to the core (src/capture_bc.c, protocol in
// src/capture_proto.h). It starts no Remote Play client session, takes no controller and
// changes no display setting. Video only: the core captures the game's sound itself.
//
// Process model (as the PoC): the main process is a small supervisor; the work runs in a forked
// child on a 2 MiB thread stack. The supervisor's watchdog asks the child to clean up after 15 s
// without progress and kills only the child after 25 s. There is no total duration: Go Live is
// open-ended, the core ends it by a CAP_STOP or by closing the socket.
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <time.h>
#include <unistd.h>

#include "capture_proto.h"
#include "inject.h"
#include "inject_broker.h"
#include "h264_timing.h"
#ifdef SL_PS5
#include <sys/sysctl.h>
#include <ps5/kernel.h>
int sceKernelSetProcessName(const char *name); // the SDK's kernel header does not declare it
#endif

#ifndef CAP_DIR
#define CAP_DIR "/data/dcord"
#endif
#ifndef CONN_FILE
#define CONN_FILE CAP_CONN_FILE
#endif
#ifndef LOCK_PATH
#define LOCK_PATH CAP_LOCK_FILE
#endif
#ifndef LOG_PATH
#define LOG_PATH CAP_DIR "/logs/capture.log"
#endif
// Mode 0 is transitional; 0x40 is the output mode Glint treats as 120 Hz. Pause in
// CAP_RECOVERING until a usable mode stabilizes (ALLOW_MODE_40 permits 0x40 for testing).
#ifndef ALLOW_MODE_40
#define ALLOW_MODE_40 0
#endif
#define FRAME_CAP 0x100000u
#define READ_META_OFF 0x300u
#define READ_META_LEN 0x300u // up to base + 0x600 (arbitrator state string)
#define FEATURE 12u
#ifndef START_WAIT_MS
#define START_WAIT_MS CAP_STARTUP_MS
#endif
#define SEND_STALL_MS 5000u
#ifndef MODE_POLL_MS
#define MODE_POLL_MS 1000u
#endif
#ifndef MODE_PAUSE_POLL_US
#define MODE_PAUSE_POLL_US 250000u
#endif
#ifndef PAUSE_HEARTBEAT_MS
#define PAUSE_HEARTBEAT_MS 5000u
#endif
#ifndef RECOVERY_MAX
#define RECOVERY_MAX 4
#define RECOVERY_WINDOW_MS 60000
#endif
#ifndef NO_PICTURE_MS
#define NO_PICTURE_MS CAP_PICTURE_MS
#endif
#ifndef MODE_WAIT_MS
#define MODE_WAIT_MS CAP_MODE_WAIT_MS // budget for changing usable modes; mode 0/0x40 pauses have no deadline
#endif

enum function {
    INITIALIZE, TERMINATE, MODE, ENABLE_SCAN, OPEN_VIDEO, START, STOP, CLOSE, BITRATE_SET, HEADERS,
    KEYFRAME, READ_VIDEO, SET_CALLBACK, CHANGE_STATE, CLEAR_CALLBACK, REMOTE_GETPID, REMOTE_MALLOC,
    REMOTE_FREE, AVCAP2_STATUS, AVCAP2_QUERY, AVCAP2_STREAM_BUFFER, REMOTE_MEMSET, FUNCTION_COUNT
};
static const char *const symbols[FUNCTION_COUNT] = {
    "sceAvcap2Initialize", "sceAvcap2Terminate", "sceAvcap2GetVideoOutMode",
    "sceAvcap2EnableScanInEncode", "sceAvcap2OpenVideo", "sceAvcap2Start", "sceAvcap2Stop",
    "sceAvcap2Close", "sceAvcap2SetVideoBitrate", "sceAvcap2GetNonVclNalUnitStream",
    "sceAvcap2RequestKeyFrame", "sceAvcap2ReadVideo", "sceResourceArbitratorSetCallback",
    "sceResourceArbitratorChangeState", "sceResourceArbitratorClearCallback", "getpid", "malloc", "free",
    "avcap2 status", "avcap2 query", "avcap2 stream buffer", "memset"
};

struct progress { _Atomic int function, target; _Atomic uint64_t heartbeat_ms; };
static struct progress *progress;
static _Atomic int quit;
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "signal cancellation must be lock-free");
static FILE *log_file;

static uint64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

static void beat(void)
{
    if (progress) atomic_store(&progress->heartbeat_ms, now_ms());
}

#define LOG_LIMIT (1024u * 1024u)
#ifndef LOG_PREV_PATH
#define LOG_PREV_PATH CAP_DIR "/logs/capture.prev.log"
#endif

static FILE *log_open(void)
{
    int fd = open(LOG_PATH, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW, 0600);
    if (fd < 0) return NULL;
    FILE *file = fdopen(fd, "a");
    if (!file) close(fd);
    return file;
}

static void log_write(const char *line)
{
    // Independent open descriptions are required: flock on a fork-inherited fd does not serialize.
    int lock_fd = open(LOG_PATH ".lock", O_CREAT | O_RDWR | O_NOFOLLOW, 0600);
    if (lock_fd < 0) return;
    if (flock(lock_fd, LOCK_EX)) { close(lock_fd); return; }
    if (log_file) fclose(log_file);
    log_file = log_open();
    if (log_file) {
        struct stat st;
        if (!fstat(fileno(log_file), &st) && st.st_size + (off_t)strlen(line) > LOG_LIMIT) {
            if (!rename(LOG_PATH, LOG_PREV_PATH)) {
                fclose(log_file);
                log_file = log_open();
            } else {
                fclose(log_file);
                log_file = NULL;
            }
        }
        if (log_file) { fputs(line, log_file); fflush(log_file); }
    }
    close(lock_fd);
}

static void log_line(const char *fmt, ...)
{
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    char entry[600];
    snprintf(entry, sizeof entry, "[capture pid=%d ms=%llu] %s\n", getpid(), (unsigned long long)now_ms(), line);
#ifndef CAPTURE_QUIET
    fputs(entry, stderr);
#endif
    log_write(entry);
}

// ---- the socket to the core ---------------------------------------------------------------

static int net_fd = -1;
static int net_dead;          // the core closed, or the socket failed: end the session
static int stop_requested;    // CAP_STOP
static int key_requested;     // CAP_KEYFRAME, not yet passed to the encoder
static uint8_t inbox[64];
static size_t inbox_len;

// Closing with unread data from the core would send a reset and could discard the last state
// message we just wrote: finish our side, drain theirs briefly, then close.
static void net_close(void)
{
    if (net_fd >= 0) {
        uint8_t sink[256];
        shutdown(net_fd, SHUT_WR);
        for (unsigned i = 0; i < 4; i++) {
            struct pollfd pf = {.fd = net_fd, .events = POLLIN};
            if (poll(&pf, 1, 50) <= 0 || recv(net_fd, sink, sizeof sink, MSG_DONTWAIT) <= 0) break;
        }
        close(net_fd);
    }
    net_fd = -1;
}

// Everything is sent whole or the connection counts as dead. Never blocks for ever: the
// supervisor's watchdog would kill the worker mid-session otherwise.
static int net_send_raw(const uint8_t *p, size_t n)
{
    uint64_t begin = now_ms();
    while (n && !net_dead) {
        ssize_t w = send(net_fd, p, n, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (w > 0) { p += w; n -= (size_t)w; beat(); continue; }
        if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) { net_dead = 1; break; }
        if (now_ms() - begin > SEND_STALL_MS) { log_line("socket send stalled"); net_dead = 1; break; }
        struct pollfd pf = {.fd = net_fd, .events = POLLOUT};
        poll(&pf, 1, 50);
        beat();
    }
    return net_dead ? -1 : 0;
}

// Header and payload; payload may be NULL when len is 0.
static int net_send(uint8_t type, uint8_t flags, const uint8_t *payload, uint32_t len)
{
    uint8_t h[CAP_HEADER_BYTES];
    cap_pack_header(h, type, flags, len);
    if (net_fd < 0 || net_dead) return -1;
    if (net_send_raw(h, sizeof h) || (len && net_send_raw(payload, len))) return -1;
    return 0;
}

// A video frame read straight behind its own header, one send.
static int net_send_inplace(uint8_t *buf, uint8_t type, uint8_t flags, uint32_t len)
{
    cap_pack_header(buf, type, flags, len);
    return net_fd < 0 || net_dead ? -1 : net_send_raw(buf, CAP_HEADER_BYTES + len);
}

static int net_state_flags(enum cap_state s, uint8_t flags, const char *text)
{
    uint8_t m[1 + 120];
    size_t t = text ? strlen(text) : 0;
    if (t > 120) t = 120;
    m[0] = (uint8_t)s;
    if (t) memcpy(m + 1, text, t);
    return net_send(CAP_STATE, flags, m, (uint32_t)(1 + t));
}

static int net_state(enum cap_state s, const char *text)
{
    return net_state_flags(s, 0, text);
}

struct start_req { uint32_t selector, fps_flag, bitrate, width, height, fps; };

// What the core sent, if anything, without waiting. Returns when the socket has nothing more.
// Only three messages exist and all are tiny; anything else ends the connection.
static void net_poll(struct start_req *start, int *got_start, int wait_ms)
{
    while (net_fd >= 0 && !net_dead) {
        struct pollfd pf = {.fd = net_fd, .events = POLLIN};
        int r = poll(&pf, 1, wait_ms);
        wait_ms = 0;
        if (r <= 0) return;
        ssize_t n = recv(net_fd, inbox + inbox_len, sizeof inbox - inbox_len, MSG_DONTWAIT);
        if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) { net_dead = 1; return; }
        if (n < 0) return;
        inbox_len += (size_t)n;
        for (;;) {
            cap_header h;
            if (inbox_len < CAP_HEADER_BYTES) break;
            if (cap_parse_header(inbox, &h) || h.flags || h.len > sizeof inbox - CAP_HEADER_BYTES) { net_dead = 1; return; }
            if (inbox_len < CAP_HEADER_BYTES + h.len) break;
            const uint8_t *p = inbox + CAP_HEADER_BYTES;
            if (h.type == CAP_STOP && !h.len) stop_requested = 1;
            else if (h.type == CAP_KEYFRAME && !h.len) key_requested = 1;
            else if (h.type == CAP_START && h.len == 24 && start && !*got_start) {
                start->selector = cap_get32(p), start->fps_flag = cap_get32(p + 4);
                start->bitrate = cap_get32(p + 8), start->width = cap_get32(p + 12);
                start->height = cap_get32(p + 16), start->fps = cap_get32(p + 20);
                *got_start = 1;
            } else { net_dead = 1; return; }
            memmove(inbox, inbox + CAP_HEADER_BYTES + h.len, inbox_len - CAP_HEADER_BYTES - h.len);
            inbox_len -= CAP_HEADER_BYTES + h.len;
        }
    }
}

static int connect_core(int fd, const struct sockaddr *address, socklen_t len, uint64_t deadline)
{
    // PS5 fcntl(O_NONBLOCK) is ineffective; use FIONBIO, with a bounded connect fallback.
    uint64_t now = now_ms();
    if (quit || now >= deadline) { errno = quit ? ECANCELED : ETIMEDOUT; return -1; }
    int one = 1;
    if (ioctl(fd, FIONBIO, &one)) {
        uint64_t wait = deadline - now < 100 ? deadline - now : 100;
        struct timeval timeout = {.tv_sec = 0, .tv_usec = (suseconds_t)(wait * 1000)};
        if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout)) return -1;
    }
    if (quit || now_ms() >= deadline) { errno = quit ? ECANCELED : ETIMEDOUT; return -1; }
    int rc = connect(fd, address, len);
    if (!rc) {
        if (quit || now_ms() >= deadline) { errno = quit ? ECANCELED : ETIMEDOUT; return -1; }
        return 0;
    }
    if (errno != EINPROGRESS && errno != EALREADY && errno != EINTR) return -1;
    while (!quit) {
        uint64_t now = now_ms();
        if (now >= deadline) break;
        uint64_t left = deadline - now;
        struct pollfd p = {.fd = fd, .events = POLLOUT};
        rc = poll(&p, 1, left > 100 ? 100 : (int)left);
        beat();
        if (rc < 0 && errno != EINTR) return -1;
        if (rc > 0) {
            int error = 0;
            socklen_t size = sizeof error;
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size)) return -1;
            if (error) { errno = error; return -1; }
            if (quit || now_ms() >= deadline) { errno = quit ? ECANCELED : ETIMEDOUT; return -1; }
            return 0;
        }
    }
    errno = quit ? ECANCELED : ETIMEDOUT;
    return -1;
}

// "<port> <token hex>\n", written by the core before it launched us.
static int net_connect(void)
{
    uint64_t deadline = now_ms() + START_WAIT_MS;
    char text[80] = {0};
    int cfd = open(CONN_FILE, O_RDONLY | O_NONBLOCK | O_NOFOLLOW);
    if (cfd < 0) { log_line("no %s", CONN_FILE); return -1; }
    struct stat cst;
    if (fstat(cfd, &cst) != 0 || !S_ISREG(cst.st_mode)) {
        close(cfd);
        log_line("bad connection file");
        return -1;
    }
    size_t n = 0;
    while (n < sizeof text - 1) {
        ssize_t got = read(cfd, text + n, sizeof text - 1 - n);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) break;
        n += (size_t)got;
    }
    close(cfd);
    text[n] = 0;
    unsigned port = 0;
    char hex[2 * CAP_TOKEN_BYTES + 1] = {0};
    if (sscanf(text, "%u %32s", &port, hex) != 2 || !port || port > 65535 || strlen(hex) != 2 * CAP_TOKEN_BYTES) {
        log_line("bad connection file");
        return -1;
    }
    uint8_t hello[4 + CAP_TOKEN_BYTES];
    cap_put32(hello, CAP_VERSION);
    for (unsigned i = 0; i < CAP_TOKEN_BYTES; i++) {
        unsigned v;
        if (sscanf(hex + 2 * i, "%2x", &v) != 1) return -1;
        hello[4 + i] = (uint8_t)v;
    }
    net_fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (net_fd < 0 || connect_core(net_fd, (struct sockaddr *)&a, sizeof a, deadline) != 0) {
        log_line("connect to the core failed (errno %d)", errno);
        net_close();
        return -1;
    }
    // Console 2026-11-09: frames left the encoder every 33 ms but reached the core in pairs
    // (Nagle holding each frame's tail until the previous one was acknowledged). Send at once.
    int one = 1;
    (void)setsockopt(net_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    return net_send(CAP_HELLO, 0, hello, sizeof hello);
}

// ---- Annex-B checks (derived from the PoC's record_file.c) ---------------------------------

static uint32_t le32(const uint8_t *p) { return cap_get32(p); }

static int has_nal(const uint8_t *p, size_t n, unsigned type)
{
    for (size_t i = 0; i + 3 < n; i++)
        if (!p[i] && !p[i + 1] && p[i + 2] == 1 && (p[i + 3] & 31) == type) return 1;
    return 0;
}

static int annexb_ok(const uint8_t *p, size_t n)
{
    return n >= 4 && p[0] == 0 && p[1] == 0 && (p[2] == 1 || (n > 4 && p[2] == 0 && p[3] == 1));
}

// The real SPS/PPS from the encoder's header blob (SPS length at 0x10, bytes at 0x18; PPS
// length at 0x98, bytes at 0xa0) as Annex-B, or -1. Nothing is guessed or hardcoded.
static int headers_annexb(const uint8_t *h, size_t n, uint8_t *out, size_t cap, size_t *len)
{
    if (n < 0xa4) return -1;
    uint32_t sps = le32(h + 0x10), pps = le32(h + 0x98);
    if (sps < 5 || sps > 128 || pps < 2 || pps > 128 || 0x18u + sps > n || 0xa0u + pps > n ||
        (h[0x18] & 31) != 7 || (h[0xa0] & 31) != 8 || cap < 8u + sps + pps) return -1;
    static const uint8_t prefix[] = {0, 0, 0, 1};
    size_t m = 0;
    memcpy(out + m, prefix, 4); m += 4;
    memcpy(out + m, h + 0x18, sps); m += sps;
    memcpy(out + m, prefix, 4); m += 4;
    memcpy(out + m, h + 0xa0, pps); m += pps;
    *len = m;
    return 0;
}

// ---- the capture session in SceRemotePlay --------------------------------------------------

enum avcap_abi { ABI_NONE, ABI_V1, ABI_V2_BUFS, ABI_V2_PLAIN };
struct buffers { uint8_t out1[0x20], out2[0x20]; };
struct avcap_cache { uint32_t sdk, abi, bitrate_call; };
static struct avcap_cache winner;
static uint32_t firmware_sdk;
#define ABI_CACHE_PATH CAP_DIR "/capture-abi"

struct capture {
    enum avcap_abi abi;
    struct buffers bufs;
    sl_inject ctx;
    intptr_t fn[FUNCTION_COUNT];
    uint64_t video, remote_frame, startup_deadline;
    int startup_done, pausing, video_unknown;
    int initialized, callback, arbitrator_running, video_open, video_start_attempted, cleanup, failed, cleanup_failed;
    uint32_t output_mode, final_mode;
};

// One result per session; the supervisor never conflates capture and cleanup.
struct session_result {
    uint64_t begin_ms, last_video_ms;
    unsigned frames;
    uint32_t api_error, initial_mode, final_mode, stable_mode;
    int cleanup_ok, transport_failed, paused_display;
    char why[100];
};
static struct session_result segment;

static int64_t remote(struct capture *c, enum function id, const uint64_t args[6])
{
    if (!c->cleanup) {
        net_poll(NULL, &(int){1}, 0);
        if (quit || net_dead || stop_requested || (!c->startup_done && now_ms() >= c->startup_deadline))
            return SL_CALL_ERROR;
    }
    if (c->ctx.quarantined && !(c->cleanup && c->ctx.aborted_restored)) { c->failed = 1; return SL_CALL_ERROR; }
    if (progress) progress->function = id + 1;
    if (id != READ_VIDEO && (id != MODE || (!c->startup_done && !c->pausing))) log_line("calling %s", symbols[id]);
    // Preserve the pinned borrowed LWP's general and extended CPU state across media calls.
    int64_t rc = c->cleanup ? sl_inject_cleanup_call(&c->ctx, c->fn[id], args) :
                            inj_call_fast(&c->ctx, c->fn[id], args, 1);
    if (progress) progress->function = 0;
    beat();
    if (c->ctx.slow_call) log_line("%s took over 1 s; waited for its return (rc 0x%llx)", symbols[id], (unsigned long long)rc);
    if (id != READ_VIDEO && (id != MODE || (!c->startup_done && !c->pausing))) log_line("%s returned 0x%llx", symbols[id], (unsigned long long)rc);
    if (rc == SL_CALL_ERROR) {
        log_line("transport failure in %s; stage=%s quarantined=%d", symbols[id],
                 c->ctx.stage ? c->ctx.stage : "unknown", c->ctx.quarantined);
        c->failed = 1;
    }
    return rc;
}
#define REMOTE(c, id, ...) remote(c, id, (const uint64_t[6]){__VA_ARGS__})
static int good(int64_t rc) { return rc != SL_CALL_ERROR && (int32_t)rc >= 0; }
static void put32(uint8_t *p, size_t at, uint32_t n) { memcpy(p + at, &n, 4); }
static void put64(uint8_t *p, size_t at, uint64_t n) { memcpy(p + at, &n, 8); }

// Offsets in Glint's scratch block include its leading output-session qword. Selector 3 is
// 720p and 4 is 1080p (native firmware construction at 0x6f8fe/0x6f964); the fps flag is 0 for
// 30 and 1 for 60. Width, height, rate budget and the actual output mode are written
// independently: changing the dimensions alone does not suffice.
static void video_params(uint8_t p[0x2e8], uint32_t mode, const struct start_req *r)
{
    memset(p, 0, 0x2e8);
    put32(p, 8, 0x2e0); put32(p, 0x10, 0x28);
    put32(p, 0x1c, 2);
    put32(p, 0x20, r->selector);
    put32(p, 0x24, r->fps_flag);
    put32(p, 0x2c, 0); // H.264
    put32(p, 0x30, FEATURE);
    put64(p, 0xc0, 0xe0); put64(p, 0xc8, 0x20);
    put32(p, 0xd0, r->bitrate); put32(p, 0xd4, r->bitrate);
    put32(p, 0xd8, (uint32_t)((r->bitrate * 1001ull + r->fps * 1000u - 1) / (r->fps * 1000u)));
    put32(p, 0xdc, 18); put32(p, 0xe0, 0x33);
    put64(p, 0x1f0, 0xf8); put64(p, 0x1f8, 0x28);
    put32(p, 0x210, r->width); put32(p, 0x214, r->height);
    put64(p, 0x220, 0x88); memset(p + 0x228, 0xff, 0x80);
    put32(p, 0x2a8, mode); put32(p, 0x2ac, 2);
    put64(p, 0x2b0, 0x10); put32(p, 0x2b4, 1); p[0x2bc] = 1;
}

static float bits_float(uint32_t b) { float f; memcpy(&f, &b, sizeof f); return f; }
static double bits_double(uint64_t b) { double d; memcpy(&d, &b, sizeof d); return d; }

#define NATIVE_CAP_BUDGET 0xffffu
#define NATIVE_CAP_BUFFER 8192u
// FW 13.60 block from Booskazed (github.com/Booskazed/ps5-discord, community branch), ported via PR #21
static void video_params_v2(uint8_t p[0x2f0], uint32_t mode, const struct start_req *r, uint32_t feature,
                            uint32_t variant, const struct buffers *bufs)
{
    const uint32_t kbps = r->bitrate / 1000u, bps = kbps * 1000u;
    const uint32_t per_frame = (uint32_t)((uint64_t)bps * 1001u / (r->fps * 1000u)); // floor(kbps * 1001 / fps)
    uint32_t budget = (uint32_t)(((uint64_t)(0x3c000u / r->fps) * 0x4444445u) >> 32); // 136 at 30 fps, 68 at 60
    if (budget > NATIVE_CAP_BUDGET) budget = NATIVE_CAP_BUDGET;
    const float divided = (float)bps / bits_float(0x3f8f5c29u); // the rate over 1.12, as a single
    uint32_t first = (uint32_t)(int64_t)(kbps * bits_double(0x3fd0c49ba5e353f8ull) + bits_double(0x4091a7999999999aull));
    uint32_t second = (uint32_t)(int64_t)(kbps * bits_double(0x3fcaeb1c432ca57aull) + bits_double(0x408157d70a3d70a4ull));
    if (first > NATIVE_CAP_BUFFER) first = NATIVE_CAP_BUFFER;
    if (second > NATIVE_CAP_BUFFER) second = NATIVE_CAP_BUFFER;
    memset(p, 0, 0x2f0);
    put64(p, 0x08, 0x2e8); put64(p, 0x10, 0x28);
    put32(p, 0x1c, variant);
    put32(p, 0x20, r->selector); put32(p, 0x24, r->fps_flag);
    put32(p, 0x30, feature);
    put64(p, 0x38, 0x58); put64(p, 0x40, 0x18);
    p[0x48] = 1; put32(p, 0x4c, budget); put32(p, 0x50, 1); put32(p, 0x54, NATIVE_CAP_BUFFER);
    put64(p, 0x58, 0x10); p[0x60] = 1; put32(p, 0x64, 9);
    put64(p, 0x68, 0x18); p[0x70] = 1;
    put64(p, 0x90, 0x30);
    put64(p, 0xc0, 0xe8); put64(p, 0xc8, 0x20);
    put32(p, 0xd0, (uint32_t)(int64_t)divided); put32(p, 0xd4, bps); put32(p, 0xd8, per_frame);
    // Live SceRemotePlay value, not the builder's default.
    put32(p, 0xdc, 0x23); put32(p, 0xe0, 0x33); put64(p, 0xe8, 0x20);
    p[0xf0] = 1;
    put32(p, 0xf4, first); put32(p, 0xf8, second); put32(p, 0xfc, budget); put32(p, 0x100, 1);
    put32(p, 0x104, NATIVE_CAP_BUFFER);
    put64(p, 0x108, 0x20); p[0x110] = 1; put32(p, 0x114, per_frame >> 3);
    put64(p, 0x128, 0x18); p[0x130] = 1; put32(p, 0x134, 0x19); put32(p, 0x138, r->fps);
    put64(p, 0x190, 0x10);
    if (bufs) {
        put64(p, 0x1a8, 0x50); put32(p, 0x1b0, 1);
        memcpy(p + 0x1b8, bufs->out1, sizeof bufs->out1);
        memcpy(p + 0x1d8, bufs->out2, sizeof bufs->out2);
    }
    put64(p, 0x1f8, 0xf8); put64(p, 0x200, 0x28);
    put32(p, 0x214, 384); put32(p, 0x218, 352); put32(p, 0x21c, 512); put64(p, 0x220, 278528);
    put64(p, 0x228, 0x88); // Zero entries; 1.0f at 0x238/0x23c produced flat pictures.
    put32(p, 0x2b0, mode); put32(p, 0x2b4, variant == 6 ? 1 : 2); // the code that fills it differs for variant 6
    put64(p, 0x2b8, 0x10); put32(p, 0x2c0, 1); p[0x2c4] = 1;
    put64(p, 0x2c8, 0x10); p[0x2d0] = 1; put32(p, 0x2d4, r->fps == 30 ? 0x37u : 0x6eu);
}

static int bind_functions(struct capture *c)
{
    for (unsigned i = 0; i < AVCAP2_STATUS; i++) {
        const char *module = i >= REMOTE_MALLOC ? "libSceLibcInternal.sprx" :
                             i == REMOTE_GETPID ? "libkernel_sys.sprx" :
                             i >= SET_CALLBACK ? "libSceResourceArbitrator.sprx" : "libSceAvcap2.sprx";
        c->fn[i] = sl_resolve_in(c->ctx.target_pid, module, symbols[i]);
        if (c->fn[i] <= 0) { log_line("missing %s in %s", symbols[i], module); return -1; }
    }
    static const char *const nids[] = {"RW88AiwmL+Y", "yN0w4tWivqs", "j7ClJpPRVQI"};
    for (unsigned i = 0; i < 3; i++) {
        intptr_t at = sl_resolve_nid_in(c->ctx.target_pid, "libSceAvcap2.sprx", nids[i]);
        c->fn[AVCAP2_STATUS + i] = at > 0 ? at : 0;
    }
    intptr_t at = sl_resolve_in(c->ctx.target_pid, "libSceLibcInternal.sprx", "memset");
    c->fn[REMOTE_MEMSET] = at > 0 ? at : 0;
    log_line("avcap2: status=%s query=%s streambuf=%s memset=%s",
             c->fn[AVCAP2_STATUS] ? "found" : "absent", c->fn[AVCAP2_QUERY] ? "found" : "absent",
             c->fn[AVCAP2_STREAM_BUFFER] ? "found" : "absent", c->fn[REMOTE_MEMSET] ? "found" : "absent");
    return 0;
}

static int read_mode(struct capture *c, uint32_t *mode)
{
    intptr_t at = c->ctx.scratch + 0x700;
    *mode = 0;
    if (sl_inject_write_at(&c->ctx, at, mode, sizeof *mode) || !good(REMOTE(c, MODE, at)) ||
        sl_inject_read_at(&c->ctx, at, mode, sizeof *mode)) return -1;
    return 0;
}

static int mode_paused(uint32_t mode) { return !mode || (mode == 0x40 && !ALLOW_MODE_40); }

// Poll the existing output-mode query every 100 ms for at most budget_ms; three equal nonzero
// readings are stable. Seeing mode 0 or blocked 0x40 returns immediately so the caller
// enters the indefinite pause path instead of timing out during a display switch.
static int wait_stable_mode(struct capture *c, uint32_t *stable, unsigned budget_ms)
{
    uint64_t deadline = now_ms() + budget_ms;
    uint32_t previous = 0;
    unsigned equal = 0;
    log_line("WAIT_STABLE (%u ms, three nonzero equal samples)", budget_ms);
    while (!quit && !net_dead && !stop_requested && !c->ctx.quarantined && now_ms() < deadline) {
        uint32_t mode;
        if (read_mode(c, &mode)) return -1;
        log_line("output mode sample=0x%x", mode);
        if (mode_paused(mode)) { *stable = mode; return 0; }
        equal = mode && mode == previous ? equal + 1 : mode ? 1 : 0;
        previous = mode;
        if (equal >= 3) { *stable = mode; return 0; }
        usleep(100000);
        beat();
        net_poll(NULL, &(int){1}, 0);
    }
    log_line("stable mode unavailable within the deadline");
    return -1;
}

// Keep mode 0/0x40 in CAP_RECOVERING without opening the encoder or imposing a deadline.
// Resume only after three consecutive equal usable mode samples; stop/EOF still cancels.
static int wait_mode_resume(struct capture *c, uint32_t *mode)
{
    uint32_t previous = 0, last_logged = UINT32_MAX;
    unsigned equal = 0;
    uint64_t last_beat = 0, begin = now_ms(), next_log = begin + 5000;
    c->pausing = 1;
    log_line("HDMI output unavailable or blocked; pausing capture until a usable mode stabilizes");
    while (!quit && !net_dead && !stop_requested && !c->ctx.quarantined) {
        uint64_t now = now_ms();
        c->startup_deadline = now + START_WAIT_MS;
        if (!last_beat || now - last_beat >= PAUSE_HEARTBEAT_MS) {
            if (net_state_flags(CAP_RECOVERING, CAP_PAUSED, "")) { c->pausing = 0; return -1; }
            last_beat = now;
        }
        uint32_t sample = 0;
        if (read_mode(c, &sample)) { c->pausing = 0; return -1; }
        if (now_ms() >= next_log) { // a silent pause hid the 2026-12-04 freeze
            log_line("paused, mode=0x%x, %u s", sample, (unsigned)((now_ms() - begin) / 1000));
            next_log = now_ms() + 5000;
        }
        if (sample != last_logged) {
            log_line("paused output mode sample=0x%x", sample);
            last_logged = sample;
        }
        if (sample && !mode_paused(sample)) {
            equal = sample == previous ? equal + 1 : 1;
            previous = sample;
            if (equal >= 3) {
                *mode = sample;
                c->pausing = 0;
                c->startup_deadline = now_ms() + START_WAIT_MS;
                log_line("HDMI output stable mode=0x%x; resuming capture", sample);
                return 0;
            }
        } else {
            equal = 0;
            previous = 0;
        }
        usleep(MODE_PAUSE_POLL_US);
        beat();
        net_poll(NULL, &(int){1}, 0);
    }
    c->pausing = 0;
    return -1;
}

static const char *abi_name(enum avcap_abi abi)
{
    return abi == ABI_V1 ? "v1" : abi == ABI_V2_BUFS ? "v2-buffers" : "v2-plain";
}

static void cache_load(void)
{
    winner = (struct avcap_cache){0};
    int fd = open(ABI_CACHE_PATH, O_RDONLY | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0) return;
    struct stat st;
    struct avcap_cache hint;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size == sizeof hint &&
        read(fd, &hint, sizeof hint) == sizeof hint && hint.abi >= ABI_V1 && hint.abi <= ABI_V2_PLAIN &&
        hint.bitrate_call <= 1 && hint.sdk == firmware_sdk) winner = hint;
    close(fd);
}

static void cache_save(struct capture *c, int bitrate_call)
{
    winner = (struct avcap_cache){firmware_sdk, c->abi, (uint32_t)bitrate_call};
    int fd = open(ABI_CACHE_PATH ".tmp", O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_NONBLOCK, 0600);
    if (fd < 0) return;
    struct stat st;
    int ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && write(fd, &winner, sizeof winner) == sizeof winner;
    close(fd);
    if (ok) rename(ABI_CACHE_PATH ".tmp", ABI_CACHE_PATH);
    else unlink(ABI_CACHE_PATH ".tmp");
}

#define OPEN_BUSY 0x81950008u
#ifndef OPEN_RETRIES
#define OPEN_RETRIES 16u
#endif
#ifndef OPEN_RETRY_US
#define OPEN_RETRY_US 250000u
#endif
#ifndef START_TRIES
#define START_TRIES 6u
#endif
#ifndef START_RETRY_US
#define START_RETRY_US 250000u
#endif

static int query_buffers(struct capture *c, intptr_t base, uint32_t mode, const struct start_req *req)
{
    uint8_t block[0x2f0], in[0x90] = {0}, zero[0x40] = {0};
    if (c->fn[AVCAP2_STATUS]) {
        if (sl_inject_write_at(&c->ctx, base + 0x1000, zero, 0x20)) { c->failed = 1; return -1; }
        int64_t rc = REMOTE(c, AVCAP2_STATUS, base + 0x1000);
        log_line("status: rc=0x%llx", (unsigned long long)rc);
        if (rc == SL_CALL_ERROR) return -1;
    }
    video_params_v2(block, mode, req, FEATURE, 2, NULL);
    put64(in, 0, sizeof in); memcpy(in + 8, block + 0x10, 0x80);
    if (sl_inject_write_at(&c->ctx, base + 0x1100, in, sizeof in) ||
        sl_inject_write_at(&c->ctx, base + 0x1200, zero, sizeof zero)) { c->failed = 1; return -1; }
    int64_t rc = REMOTE(c, AVCAP2_QUERY, base + 0x1100, base + 0x1200, base + 0x1220);
    log_line("buffers: rc=0x%llx", (unsigned long long)rc);
    if (!good(rc)) return -1;
    if (sl_inject_read_at(&c->ctx, base + 0x1200, &c->bufs, sizeof c->bufs)) { c->failed = 1; return -1; }
    return memcmp(c->bufs.out1, zero, 0x20) && memcmp(c->bufs.out2, zero, 0x20) ? 0 : -1;
}

static int reset_encoder(struct capture *c, uint32_t *mode)
{
    if (!good(REMOTE(c, TERMINATE))) return -1;
    c->initialized = 0;
    if (!good(REMOTE(c, INITIALIZE))) return -1;
    c->initialized = 1;
    if (wait_stable_mode(c, mode, MODE_WAIT_MS)) return -1;
    return mode_paused(*mode) ? wait_mode_resume(c, mode) : 0;
}

static int64_t open_attempt(struct capture *c, intptr_t base, uint32_t mode, const struct start_req *req)
{
    uint8_t block[0x2f0];
    if (c->abi == ABI_V1) video_params(block, mode, req);
    else video_params_v2(block, mode, req, FEATURE, 2, c->abi == ABI_V2_BUFS ? &c->bufs : NULL);
    if (sl_inject_write_at(&c->ctx, base, block, c->abi == ABI_V1 ? 0x2e8 : sizeof block)) return SL_CALL_ERROR;
    int64_t rc = REMOTE(c, OPEN_VIDEO, base, base + 8, 0);
    log_line("open: abi=%s scan=%d rc=0x%llx", abi_name(c->abi), c->abi == ABI_V1, (unsigned long long)rc);
    return rc;
}

static int64_t open_adaptive(struct capture *c, intptr_t base, uint32_t *mode, const struct start_req *req)
{
    const int v2 = c->fn[AVCAP2_QUERY] && c->fn[AVCAP2_STREAM_BUFFER] && c->fn[REMOTE_MEMSET];
    enum avcap_abi primary = winner.abi && (winner.abi == ABI_V1 || v2) ? winner.abi : ABI_V1;
    enum avcap_abi plan[] = {primary, ABI_V1, ABI_V2_BUFS, ABI_V2_PLAIN};
    int scan = 0, dirty = 0, queried = 0, have = 0;
    int64_t rc = SL_CALL_ERROR;
    for (unsigned i = 0; i < sizeof plan / sizeof *plan; i++) {
        enum avcap_abi abi = plan[i];
        if ((i && abi == primary) || (abi != ABI_V1 && !v2)) continue;
        if (dirty || (scan && abi != ABI_V1)) {
            if (reset_encoder(c, mode)) return SL_CALL_ERROR;
            scan = dirty = 0;
            queried = 0;
        }
        if (abi != ABI_V1) {
            if (!queried) { have = query_buffers(c, base, *mode, req) == 0; queried = 1; }
            if (c->failed || c->ctx.quarantined) return SL_CALL_ERROR;
            if (abi == ABI_V2_BUFS && !have) continue;
            if (abi == ABI_V2_PLAIN && have && abi != primary) continue;
        }
        c->abi = abi;
        if (abi == ABI_V1 && !scan) {
            if (!good(REMOTE(c, ENABLE_SCAN))) return SL_CALL_ERROR;
            scan = 1;
        }
        // Give the primary its contention budget before probing another ABI.
        for (unsigned retry = 0;; retry++) {
            rc = open_attempt(c, base, *mode, req);
            if (good(rc)) {
                log_line("open: selected abi=%s cached=%d", abi_name(c->abi), winner.abi == (unsigned)c->abi);
                return rc;
            }
            if (rc == SL_CALL_ERROR) return rc;
            if ((uint32_t)rc != OPEN_BUSY || i || retry >= OPEN_RETRIES) break;
            usleep(OPEN_RETRY_US); beat(); net_poll(NULL, &(int){1}, 0);
            uint32_t fresh = 0;
            if (read_mode(c, &fresh)) return SL_CALL_ERROR;
            if (mode_paused(fresh)) { if (wait_mode_resume(c, &fresh)) return SL_CALL_ERROR; }
            *mode = fresh;
        }
        dirty = (uint32_t)rc != OPEN_BUSY;
    }
    return rc;
}

static int take_handle(struct capture *c, intptr_t base)
{
    c->video_unknown = 1;
    if (sl_broker_read_cleanup(&c->ctx, base, &c->video, 8) || !c->video) {
        c->video = 0;
        if (sl_broker_read_cleanup(&c->ctx, base, &c->video, 8) || !c->video) {
            c->cleanup_failed = 1; return -1;
        }
    }
    c->video_unknown = 0; c->video_open = 1;
    return 0;
}

#define STREAM_BUFFER_MAX (64u << 20)
#define START_NO_STREAMBUF 0x80c78000u
// v1 open worked but Start wanted a primed stream buffer (13.60-style).
// Kept for the helper's lifetime so reopens skip the failed first Start.
static int v1_fill;
static int prepare_stream_buffer(struct capture *c, intptr_t base)
{
    if (c->abi == ABI_V1 && !v1_fill) return 0;
    uint64_t out[2] = {0};
    if (!c->fn[AVCAP2_STREAM_BUFFER]) return 0;
    if (sl_inject_write_at(&c->ctx, base + 0x1300, out, sizeof out)) return -1;
    int64_t rc = REMOTE(c, AVCAP2_STREAM_BUFFER, c->video, base + 0x1300, base + 0x1308);
    if (rc == SL_CALL_ERROR) { log_line("streambuf: rc=0x%llx size=0; Start may return 0x80c78000", (unsigned long long)rc); return -1; }
    if (sl_inject_read_at(&c->ctx, base + 0x1300, out, sizeof out)) {
        log_line("streambuf: output unreadable; Start may return 0x80c78000"); return -1;
    }
    log_line("streambuf: rc=0x%llx size=%llu", (unsigned long long)rc, (unsigned long long)out[1]);
    if (!good(rc) || !out[0] || !out[1] || out[1] > STREAM_BUFFER_MAX ||
        out[0] < 0x10000 || out[0] >= 0x800000000000ull || out[1] > 0x800000000000ull - out[0] || !c->fn[REMOTE_MEMSET]) {
        log_line("streambuf: unavailable; Start may return 0x80c78000"); return 0;
    }
    return REMOTE(c, REMOTE_MEMSET, out[0], 0x80, out[1]) == SL_CALL_ERROR ? -1 : 0;
}

static int start_adaptive(struct capture *c, intptr_t base, uint32_t *mode, const struct start_req *req)
{
    unsigned tries = c->abi == ABI_V1 ? 1u : START_TRIES;
    for (unsigned attempt = 0; attempt < tries; attempt++) {
        if (prepare_stream_buffer(c, base)) return -1;
        const int with_rate = c->abi == ABI_V1 || attempt > 0 ||
                              (winner.abi == (unsigned)c->abi && winner.bitrate_call);
        if (with_rate) {
            uint8_t rate[16] = {0};
            put64(rate, 0, 16); put32(rate, 8, req->bitrate); put32(rate, 12, req->bitrate);
            if (sl_inject_write_at(&c->ctx, base + 0x780, rate, sizeof rate) ||
                !good(REMOTE(c, BITRATE_SET, c->video, base + 0x780))) return -1;
        }
        c->video_start_attempted = 1;
        int64_t rc = REMOTE(c, START, c->video);
        log_line("start: try=%u bitrate_call=%d rc=0x%llx", attempt + 1, with_rate, (unsigned long long)rc);
        if (good(rc)) { cache_save(c, with_rate); return 0; }
        if (rc == SL_CALL_ERROR) return -1;
        if (attempt + 1 >= tries) {
            // The encoder library is byte-identical on 13.00-13.60, so a firmware between
            // them may take the v1 block yet need the 13.60 stream-buffer fill. One retry.
            if (c->abi != ABI_V1 || v1_fill || (uint32_t)rc != START_NO_STREAMBUF) return -1;
            v1_fill = 1; tries++;
            log_line("start: v1 needs stream buffer; retrying");
        }
        if (!good(REMOTE(c, CLOSE, c->video))) return -1;
        c->video_open = c->video_start_attempted = 0; c->video = 0;
        usleep(START_RETRY_US); beat();
        if (!good(open_attempt(c, base, *mode, req)) || take_handle(c, base)) return -1;
    }
    return -1;
}

static void cleanup(struct capture *c)
{
    c->cleanup = 1;
    sl_broker_set_cancel(NULL);
    if (!c->ctx.quarantined || c->ctx.aborted_restored) {
        if (c->video_open) {
            if (c->video_start_attempted && !good(REMOTE(c, STOP, c->video))) c->failed = c->cleanup_failed = 1;
            if (!good(REMOTE(c, CLOSE, c->video))) c->failed = c->cleanup_failed = 1;
        }
        // free() has no return value; only transport completion is meaningful.
        if (c->remote_frame && REMOTE(c, REMOTE_FREE, c->remote_frame) == SL_CALL_ERROR) c->failed = c->cleanup_failed = 1;
        if (c->output_mode && !c->ctx.quarantined) {
            uint32_t after = 0;
            if (read_mode(c, &after))
                log_line("HDMI mode before=0x%x after=unavailable", c->output_mode);
            else {
                c->final_mode = after;
                log_line("HDMI mode before=0x%x after=0x%x", c->output_mode, after);
            }
        }
        // Release the encoder budget on every firmware; from Booskazed's fork (94fada3).
        if (c->arbitrator_running) {
            static const char stop[] = "STOP";
            // ponytail: log-only until a 13.00 console shows STOP returning 0; then a failure may fail cleanup.
            if (sl_inject_write_at(&c->ctx, c->ctx.scratch + 0x600, stop, sizeof stop) &&
                sl_inject_write_at(&c->ctx, c->ctx.scratch + 0x600, stop, sizeof stop)) {
                c->failed = c->cleanup_failed = 1;
                log_line("arbitrator STOP not sent; cleanup incomplete");
            } else {
                int64_t result = REMOTE(c, CHANGE_STATE, FEATURE, c->ctx.scratch + 0x600);
                if (result == SL_CALL_ERROR) {
                    c->failed = c->cleanup_failed = 1;
                    log_line("arbitrator STOP transport failed; cleanup incomplete");
                } else
                    c->arbitrator_running = 0;
                log_line("arbitrator STOP returned 0x%llx", (unsigned long long)result);
            }
        }
        if (c->callback && !good(REMOTE(c, CLEAR_CALLBACK, FEATURE))) c->failed = c->cleanup_failed = 1;
        if (c->initialized && !good(REMOTE(c, TERMINATE))) c->failed = c->cleanup_failed = 1;
    } else {
        c->failed = c->cleanup_failed = 1;
        log_line("remote calls quarantined; service cleanup incomplete, reboot may be needed");
    }
    if (c->video_unknown) {
        c->failed = c->cleanup_failed = 1;
        log_line("OpenVideo succeeded but ownership is uncertain; Terminate is not a verified Close");
    }
    if (sl_inject_end(&c->ctx)) { log_line("detach failed"); c->failed = c->cleanup_failed = 1; }
}

static void why(const char *text) { if (!segment.why[0]) snprintf(segment.why, sizeof segment.why, "%s", text); }

enum session_end { SESS_STOPPED, SESS_RECOVERABLE, SESS_PAUSED, SESS_FAILED };

// Retry empty reads until the picture guard, then use bounded recovery; from Booskazed's fork (44d3c28).
static int recoverable_read_error(uint32_t e) { return e == 0x81950009u || e == 0x81950002u; }

struct recovery_window {
    uint64_t at[RECOVERY_MAX]; // monotonic ms when each recent recovery started, oldest replaced first
    int used[RECOVERY_MAX];
    unsigned next;
};
_Static_assert(RECOVERY_MAX > 0, "RECOVERY_MAX must be positive");

static unsigned recovery_recent(const struct recovery_window *w, uint64_t now)
{
    unsigned recent = 0;
    if (!w) return 0;
    for (unsigned i = 0; i < RECOVERY_MAX; i++)
        if (w->used[i] && (now < w->at[i] || now - w->at[i] < (uint64_t)RECOVERY_WINDOW_MS))
            recent++;
    return recent;
}

static int recovery_allowed(const struct recovery_window *w, uint64_t now)
{
    return recovery_recent(w, now) < (unsigned)RECOVERY_MAX;
}

static unsigned recovery_record(struct recovery_window *w, uint64_t now)
{
    w->at[w->next] = now;
    w->used[w->next] = 1;
    w->next = (w->next + 1u) % (unsigned)RECOVERY_MAX;
    return recovery_recent(w, now);
}

static int rpc_cancelled(void);

// One capture session: attach, open the encoder, stream until the core stops it or something
// fails, then tear everything down. `reopens` bounds encoder retries in a stable mode at each
// qualifying fault (RECOVERY.md); `paused` carries an active display pause across session
// re-entry so transitional mode zero or changing modes cannot time out startup before resuming.
static enum session_end capture_session(const struct start_req *req,
                                        const struct recovery_window *reopens, int paused)
{
    sl_broker_set_cancel(rpc_cancelled);
    memset(&segment, 0, sizeof segment);
    struct capture c = {.startup_deadline = now_ms() + START_WAIT_MS};
    uint8_t *frame = NULL;
    int first_idr = 0, may_recover = 0;
    int64_t window_gap = 0, last_read_us = 0;
    size_t window_max = 0, window_idr = 0;
    unsigned gaps[CAP_GAP_BUCKETS] = {0};
    enum session_end end = SESS_FAILED;
    uint8_t headers[0x200], annexb[512];
    size_t annexb_len = 0;

    if (sl_inject_begin("SceRemotePlay", &c.ctx)) {
        log_line("attach failed: stage=%s errno=%d rip=0x%llx lwp=%d", c.ctx.stage, c.ctx.last_errno,
                 (unsigned long long)c.ctx.last_rip, (int)c.ctx.thread_pid);
        why("Capture could not start.");
        goto done;
    }
    if (progress) progress->target = c.ctx.target_pid;
    log_line("attached: pid=%d lwp=%d rip=0x%llx scratch=0x%llx", (int)c.ctx.target_pid, (int)c.ctx.thread_pid,
             (unsigned long long)c.ctx.last_rip, (unsigned long long)c.ctx.scratch);
    if (c.ctx.scratch <= 0 || c.ctx.scratch_len < 0x4000 || bind_functions(&c)) {
        log_line("setup failed: scratch=0x%llx len=0x%zx stage=%s", (unsigned long long)c.ctx.scratch,
                 (size_t)c.ctx.scratch_len, c.ctx.stage);
        why("Capture could not start."); goto done;
    }
    if (!good(REMOTE(&c, INITIALIZE))) { log_line("Initialize failed: stage=%s", c.ctx.stage); why("Capture could not start."); goto done; }
    c.initialized = 1;
    uint32_t mode = 0;
    intptr_t base = c.ctx.scratch;
    if (paused) {
        if (wait_mode_resume(&c, &mode)) {
            why("The display mode could not be checked.");
            goto done;
        }
    } else {
        // Transitional mode zero and blocked 0x40 enter the same open-ended pause.
        if (wait_stable_mode(&c, &mode, MODE_WAIT_MS)) { why("The display is changing. Try again."); goto done; }
        log_line("HDMI output mode=0x%x; display settings will not be changed", mode);
        if (mode_paused(mode)) {
            if (wait_mode_resume(&c, &mode)) {
                why("The display mode could not be checked.");
                goto done;
            }
        }
    }
    c.output_mode = segment.initial_mode = mode;
    if (!good(REMOTE(&c, SET_CALLBACK, FEATURE, c.fn[REMOTE_GETPID]))) goto done;
    c.callback = 1;
    static const char running[] = "RUNNING";
    if (sl_inject_write_at(&c.ctx, base + 0x600, running, sizeof running) ||
        !good(REMOTE(&c, CHANGE_STATE, FEATURE, base + 0x600))) goto done;
    c.arbitrator_running = 1;
    int64_t opened = open_adaptive(&c, base, &mode, req);
    if (!good(opened)) {
        log_line("OpenVideo failed: result=0x%llx mode=0x%x profile=%ux%u@%u bitrate=%u stage=%s errno=%d quarantined=%d",
                 (unsigned long long)opened, mode, req->width, req->height, req->fps, req->bitrate,
                 c.ctx.stage ? c.ctx.stage : "unknown", c.ctx.last_errno, c.ctx.quarantined);
        why("The console's encoder would not open."); goto done;
    }
    if (take_handle(&c, base)) { why("The encoder opened but its handle could not be read."); goto done; }
    if (start_adaptive(&c, base, &mode, req)) { why("The console's encoder would not start."); goto done; }

    int headers_ready = 0;
    for (unsigned i = 0; i < 20 && !quit && !net_dead && !stop_requested && now_ms() < c.startup_deadline; i++) {
        net_poll(NULL, &(int){1}, 0);
        if (quit || net_dead || stop_requested) goto done;
        memset(headers, 0, sizeof headers);
        if (sl_inject_write_at(&c.ctx, base + 0x2000, headers, sizeof headers) ||
            !good(REMOTE(&c, HEADERS, c.video, base + 0x2000)) ||
            sl_inject_read_at(&c.ctx, base + 0x2000, headers, sizeof headers)) goto done;
        if (!headers_annexb(headers, sizeof headers, annexb, sizeof annexb, &annexb_len)) { headers_ready = 1; break; }
        usleep(50000);
        beat();
    }
    if (!headers_ready || quit || net_dead || stop_requested || now_ms() >= c.startup_deadline) { why("The encoder gave no picture headers."); goto done; }
    if (capture_h264_timing(annexb, &annexb_len, sizeof annexb, req->fps)) {
        why("The encoder gave unsupported picture timing.");
        goto done;
    }
    uint8_t profile[16];
    cap_put32(profile, req->width); cap_put32(profile + 4, req->height);
    cap_put32(profile + 8, req->fps); cap_put32(profile + 12, mode);
    if (net_send(CAP_PROFILE, 0, profile, sizeof profile) ||
        net_send(CAP_HEADERS, 0, annexb, (uint32_t)annexb_len)) goto done;
    int64_t allocated = REMOTE(&c, REMOTE_MALLOC, FRAME_CAP);
    if (allocated == SL_CALL_ERROR || allocated <= 0) goto done;
    c.remote_frame = (uint64_t)allocated;
    // Journal and zero the READ_VIDEO metadata output range so sl_inject_end restores it.
    static const uint8_t read_meta_zero[READ_META_LEN];
    if (sl_inject_write_at(&c.ctx, base + READ_META_OFF, read_meta_zero, sizeof read_meta_zero)) goto done;
    frame = malloc(CAP_HEADER_BYTES + FRAME_CAP);
    if (!frame || !good(REMOTE(&c, KEYFRAME, c.video))) goto done;
    net_poll(NULL, &(int){1}, 0);
    if (quit || net_dead || stop_requested || now_ms() >= c.startup_deadline) goto done;
    segment.begin_ms = now_ms();
    uint64_t last_key = segment.begin_ms, next_mode = segment.begin_ms;
    c.startup_done = 1;
    uint64_t last_picture = segment.begin_ms;
    uint32_t observed_mode = c.output_mode;
    unsigned mode_misses = 0;
    int read_nothing = 0;
    while (!quit && !net_dead && !stop_requested) {
        net_poll(NULL, &(int){1}, 0);
        if (net_dead || stop_requested) break;
        if (now_ms() >= next_mode) {
            uint32_t current = 0;
            int mode_ok = read_mode(&c, &current) == 0;
            next_mode = now_ms() + MODE_POLL_MS;
            if (!mode_ok) {
                if (c.failed || c.ctx.quarantined || ++mode_misses >= 3) {
                    why("The display mode could not be checked."); goto done;
                }
                log_line("output mode query missed (%u of 3); picture reads continue", mode_misses);
            } else {
                mode_misses = 0;
                if (mode_paused(current)) {
                    log_line("output mode changed to 0x%x; pausing capture", current);
                    segment.paused_display = 1;
                    net_state_flags(CAP_RECOVERING, CAP_PAUSED, "");
                    goto done;
                }
                // Other mode changes may precede the validated ReadVideo error. Keep reading
                // so bounded encoder recovery can run in an otherwise usable mode.
                if (current != observed_mode) {
                    log_line("output mode changed 0x%x -> 0x%x; waiting for picture progress", observed_mode, current);
                    observed_mode = current;
                }
            }
        }
        if (key_requested) {
            key_requested = 0;
            if (!good(REMOTE(&c, KEYFRAME, c.video))) goto done;
        }
        // No IDR yet after a second: ask again. No picture in ten: the encoder is not working.
        if (!first_idr && now_ms() - last_key >= 1000) {
            if (now_ms() - segment.begin_ms > NO_PICTURE_MS) { why("The encoder produced no picture."); goto done; }
            last_key = now_ms();
            if (!good(REMOTE(&c, KEYFRAME, c.video))) goto done;
        }
        if (now_ms() - last_picture >= NO_PICTURE_MS) {
            if (read_nothing && !c.ctx.quarantined) {
                segment.api_error = 0x81950002u;
                may_recover = segment.frames && recovery_allowed(reopens, now_ms());
                if (may_recover) net_state(CAP_RECOVERING, "");
                if (!wait_stable_mode(&c, &segment.stable_mode, MODE_WAIT_MS) && mode_paused(segment.stable_mode))
                    segment.paused_display = 1;
            }
            why("The picture stopped."); goto done;
        }
        int64_t n = REMOTE(&c, READ_VIDEO, c.video, c.remote_frame, FRAME_CAP, base + READ_META_OFF, 0);
        read_nothing = n != SL_CALL_ERROR && (int32_t)n == (int32_t)0x81950002u;
        if (read_nothing) {
            usleep(1000);
            continue;
        }
        if (n == SL_CALL_ERROR || n < 0 || n > FRAME_CAP) {
            log_line("ReadVideo failed: 0x%llx", (unsigned long long)n);
            if (n != SL_CALL_ERROR && (int32_t)n < 0) segment.api_error = (uint32_t)n;
            // Only the observed API error is a recovery candidate. Oversize frames, unknown
            // errors and quarantined transport never are.
            if (recoverable_read_error(segment.api_error) && !c.ctx.quarantined) {
                may_recover = segment.frames && recovery_allowed(reopens, now_ms());
                if (may_recover) net_state(CAP_RECOVERING, "");
                if (!wait_stable_mode(&c, &segment.stable_mode, MODE_WAIT_MS) && mode_paused(segment.stable_mode))
                    segment.paused_display = 1;
            }
            why("The picture stopped.");
            goto done;
        }
        if (n < 5) {
            usleep(1000);
            continue;
        }
        if (sl_inject_read_at(&c.ctx, (intptr_t)c.remote_frame, frame + CAP_HEADER_BYTES, (size_t)n)) goto done;
        uint8_t *au = frame + CAP_HEADER_BYTES;
        if (!annexb_ok(au, (size_t)n)) { log_line("invalid frame (not Annex-B)"); why("The encoder sent a bad picture."); goto done; }
        const int idr = has_nal(au, (size_t)n, 5);
        if (!first_idr && !idr) continue; // wait for the first IDR; nothing earlier is decodable
        if (!first_idr) {
            log_line("first idr: %zu bytes", (size_t)n);
            if (n < 3000) log_line("warning: picture may be black; send this log");
            first_idr = 1;
            if (net_state(CAP_LIVE, "")) goto done;
        }
        size_t au_len = (size_t)n;
        if (has_nal(au, au_len, 7) && capture_h264_timing(au, &au_len, FRAME_CAP, req->fps)) {
            why("The encoder gave unsupported picture timing."); goto done;
        }
        {   // when each frame came out of the encoder, against the frame period
            struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
            const int64_t us = (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
            if (last_read_us) gaps[cap_gap_bucket(us - last_read_us, 1000000 / (long long)req->fps)]++;
            last_read_us = us;
        }
        if (net_send_inplace(frame, CAP_VIDEO, idr ? CAP_KEY : 0, (uint32_t)au_len)) break;
        const uint64_t got = (uint64_t)now_ms();
        if (segment.frames && (int64_t)(got - last_picture) > window_gap) window_gap = (int64_t)(got - last_picture);
        if (au_len > window_max) window_max = au_len;
        if (idr && au_len > window_idr) window_idr = au_len;
        last_picture = got;
        segment.frames++;
        segment.last_video_ms = got - segment.begin_ms;
        if (segment.frames <= 3 || segment.frames % (req->fps * 10) == 0) {
            // Viewer-side hiccups (2026-11-09): the largest gap and frames of the last 10 s.
            log_line("frames=%u last=%zu bytes; 10 s: max gap %lld ms, largest %zu, largest IDR %zu; "
                     "gaps vs period <.5 %u <.9 %u ~1 %u <1.5 %u <2.5 %u more %u", segment.frames,
                     (size_t)n, (long long)window_gap, window_max, window_idr, gaps[0], gaps[1], gaps[2], gaps[3],
                     gaps[4], gaps[5]);
            window_gap = 0; window_max = window_idr = 0;
            memset(gaps, 0, sizeof gaps);
        }
    }
    end = SESS_STOPPED;
done:
    free(frame);
    cleanup(&c);
    segment.final_mode = c.final_mode;
    segment.cleanup_ok = !c.cleanup_failed && (!c.ctx.quarantined || c.ctx.aborted_restored);
    // The supervisor can still recover or release the target after this worker exits.
    // Report the failed cleanup without predicting that the console needs a restart.
    if (!segment.cleanup_ok)
        snprintf(segment.why, sizeof segment.why, "Capture cleanup failed.");
    segment.transport_failed = c.ctx.quarantined && !c.ctx.aborted_restored;
    // A stop (the core's, or its disappearance, or ours) is the normal end whatever stopped
    // the setup; only a failed cleanup makes it a failure.
    if (end == SESS_STOPPED || quit || net_dead || stop_requested)
        return segment.cleanup_ok ? SESS_STOPPED : SESS_FAILED;
    if (segment.paused_display && segment.cleanup_ok && !segment.transport_failed)
        return SESS_PAUSED;
    if (recoverable_read_error(segment.api_error) && may_recover && segment.cleanup_ok && !segment.transport_failed &&
        segment.stable_mode && segment.frames)
        return mode_paused(segment.stable_mode) ? SESS_PAUSED : SESS_RECOVERABLE;
    return SESS_FAILED;
}

static int rpc_cancelled(void)
{
    net_poll(NULL, &(int){1}, 0);
    return quit || net_dead || stop_requested;
}

// The worker: connect, wait for the core's start, run the session, recover at most once.
static int helper_run(void)
{
    uint32_t kernel = 0;
    firmware_sdk = 0;
#ifdef SL_PS5
    size_t sdk_len = sizeof firmware_sdk;
    (void)sysctlbyname("kern.sdk_version", &firmware_sdk, &sdk_len, NULL, 0);
    kernel = kernel_get_fw_version();
#endif
    log_line("fw: sdk=0x%08x kernel=0x%08x", firmware_sdk, kernel);
    cache_load();
    if (net_connect()) return 1;
    struct start_req req = {0};
    int got = 0;
    for (uint64_t begin = now_ms(); !got && !net_dead && !quit && !stop_requested && now_ms() - begin < START_WAIT_MS;) {
        net_poll(&req, &got, 100);
        beat();
    }
    if (!got || stop_requested) { net_close(); return stop_requested ? 0 : 1; }
    const int sel_ok = (req.selector == 3 && req.width == 1280 && req.height == 720) ||
                       (req.selector == 4 && req.width == 1920 && req.height == 1080);
    if (!sel_ok || req.fps_flag > 1 || req.fps != (req.fps_flag ? 60u : 30u) || req.bitrate < 500000 || req.bitrate > 30000000) {
        log_line("refusing an unsupported profile");
        net_state(CAP_ERROR, "Unsupported capture profile.");
        net_close();
        return 1;
    }
    log_line("start: %ux%u@%u bitrate=%u", req.width, req.height, req.fps, req.bitrate);
    if (ALLOW_MODE_40)
        log_line("test build: the 120 Hz output mode (0x40) is allowed");
    net_state(CAP_STARTING, "");
    // Console 2026-11-09: launching a game changes the HDMI output twice about 3 s apart; with
    // one recovery per Go Live the second change ended the stream. Each reopened session must
    // deliver frames before it may recover again (capture_session), and at most RECOVERY_MAX
    // reopens fall within any RECOVERY_WINDOW_MS, so a broken encoder still ends with an error.
    int rc = 1, paused = 0;
    struct recovery_window reopens = {0};
    for (;;) {
        enum session_end e = capture_session(&req, &reopens, paused);
        if (e == SESS_STOPPED) { rc = 0; break; }
        if (e == SESS_PAUSED && !net_dead && !quit && !stop_requested) {
            paused = 1;
            log_line("paused for display switch; waiting to resume");
            continue;
        }
        paused = 0;
        if (e == SESS_RECOVERABLE && !net_dead && !quit && !stop_requested) {
            unsigned recent = recovery_record(&reopens, now_ms());
            log_line("recovery %u of %d in a minute: fresh session (mode 0x%x)", recent, RECOVERY_MAX,
                     segment.stable_mode);
            continue;
        }
        net_state(CAP_ERROR, segment.why[0] ? segment.why : "Capture failed.");
        break;
    }
    net_close();
    log_line("helper done rc=%d", rc);
    return rc;
}

// ---- process: lock, supervisor, worker ---------------------------------------------------


// Idle time, not total time: Go Live has no duration. After 15 s without progress the worker
// is asked to clean up; after 25 s only it is killed.
#ifndef WATCHDOG_SOFT_MS
#define WATCHDOG_SOFT_MS 15000u
#define WATCHDOG_HARD_MS 25000u
#define TERM_GRACE_MS 10000u
#endif
#ifndef RECOVERY_POLL_US
#define RECOVERY_POLL_US 2000000u // 2 s between restore attempts: a held SceRemotePlay blocks user switches
#endif
#define RESTORE_MAX_ATTEMPTS 4u // then release it (6 s of waits + up to 2 s per stop: at most ~14 s): the system relaunches SceRemotePlay
static int watchdog_state(uint64_t idle)
{
    return idle >= WATCHDOG_HARD_MS ? 2 : idle >= WATCHDOG_SOFT_MS ? 1 : 0;
}

// Read heartbeat before the clock and clamp future beats; from Booskazed's fork (6d50702).
static uint64_t idle_ms(uint64_t heartbeat, uint64_t now) { return now > heartbeat ? now - heartbeat : 0; }

static sl_broker supervisor;
struct supervision { pid_t child; int lock_fd; };
static void *supervise(void *arg)
{
    const struct supervision *s = arg;
    pid_t child = s->child;
    int lock_fd = s->lock_fd;
    int status = 0, term_sent = 0, worker_failed = 0;
    uint64_t term_deadline = 0;
    for (;;) {
        pid_t rc = waitpid(child, &status, WNOHANG);
        if (rc == child) break;
        if (rc < 0 && errno != EINTR) {
            kill(child, SIGKILL);
            while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
            worker_failed = 1; break;
        }
        const uint64_t heartbeat = atomic_load(&progress->heartbeat_ms);
        int watchdog = watchdog_state(idle_ms(heartbeat, now_ms()));
        if (!term_sent && (quit || watchdog >= 1)) {
            log_line("watchdog requesting graceful cleanup");
            kill(child, SIGTERM); term_sent = 1; term_deadline = now_ms() + TERM_GRACE_MS;
        }
        if (watchdog == 2 || (term_sent && now_ms() >= term_deadline)) {
            int id = progress->function;
            log_line("watchdog killing ONLY the owned worker; target=%d stage=%s; reboot may be needed",
                     progress->target, id > 0 && id <= FUNCTION_COUNT ? symbols[id - 1] : "local work");
            kill(child, SIGKILL);
            while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
            break;
        }
        int broker_rc = sl_broker_poll(&supervisor, 25);
        if (broker_rc < 0) {
            // The worker may have died mid-request, or violated framing. Reap it before
            // recovering the private context; never run worker cleanup concurrently.
            kill(child, SIGKILL);
            while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
            worker_failed = broker_rc == -2; break;
        }
    }
    log_line("worker status=0x%x", status);
    if (supervisor.context.attached) {
        worker_failed = 1;
        log_line("supervisor recovering owned target after worker exit; encoder cleanup unconfirmed, reboot may be needed");
    }
    for (unsigned attempts = 1;; attempts++) {
        int recovered = sl_broker_recover(&supervisor);
        if ((recovered == 0 || recovered == SL_END_GONE) && !sl_broker_close(&supervisor)) break;
        worker_failed = 1;
        if (attempts >= RESTORE_MAX_ATTEMPTS) {
            // Do not detach into partially restored code. Exiting the entire tracer lets
            // the kernel terminate the tracee and the system restart SceRemotePlay.
            log_line("restoration incomplete at %s after %u attempts; supervisor exiting to release target=%d; SceRemotePlay may restart",
                     supervisor.context.stage ? supervisor.context.stage : "unknown", attempts,
                     supervisor.context.target_pid);
            _exit(1);
        }
        log_line("restoration incomplete at %s; supervisor retaining tracer and retrying (%u/%u)",
                 supervisor.context.stage ? supervisor.context.stage : "unknown", attempts, RESTORE_MAX_ATTEMPTS);
        struct timespec delay = {.tv_sec = RECOVERY_POLL_US / 1000000u,
                                 .tv_nsec = (RECOVERY_POLL_US % 1000000u) * 1000u};
        while (nanosleep(&delay, &delay) && errno == EINTR) {}
    }
    munmap(progress, sizeof *progress); progress = NULL;
    close(lock_fd);
    if (log_file) fclose(log_file);
    return (void *)(intptr_t)(!worker_failed && WIFEXITED(status) ? WEXITSTATUS(status) : 1);
}

#ifndef CAPTURE_NO_MAIN
static void on_signal(int sig) { (void)sig; quit = 1; }
static void *worker(void *unused) { (void)unused; return (void *)(intptr_t)helper_run(); }
int main(void)
{
#ifdef SL_PS5
    sceKernelSetProcessName(CAP_PROCESS_NAME);
#endif
    if (mkdir(CAP_DIR, 0700) && errno != EEXIST) return 1;
    if (mkdir(CAP_DIR "/logs", 0700) && errno != EEXIST) return 1;
    int lock_fd = open(LOCK_PATH, O_CREAT | O_RDWR, 0600);
    if (lock_fd < 0 || flock(lock_fd, LOCK_EX | LOCK_NB)) return 1; // one helper at a time
    (void)rename(LOG_PATH, LOG_PREV_PATH); // the previous session
    log_file = log_open();
    progress = mmap(NULL, sizeof *progress, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
    if (progress == MAP_FAILED) return 1;
    memset(progress, 0, sizeof *progress);
    signal(SIGTERM, on_signal); signal(SIGINT, on_signal); signal(SIGPIPE, SIG_IGN);
    atomic_init(&progress->function, 0);
    atomic_init(&progress->target, 0);
    atomic_init(&progress->heartbeat_ms, now_ms());
    if (sl_broker_open(&supervisor)) return 1;
    pid_t child = fork();
    if (child < 0) return 1;
    if (!child) {
#ifdef SL_PS5
        sceKernelSetProcessName(CAP_WORKER_NAME); // the parent stays the supervisor
#endif
        sl_broker_worker(&supervisor);
        pthread_attr_t attr;
        pthread_t thread;
        if (pthread_attr_init(&attr)) _exit(1);
        int rc = pthread_attr_setstacksize(&attr, 2u * 1024u * 1024u);
        if (!rc) rc = pthread_create(&thread, &attr, worker, NULL);
        pthread_attr_destroy(&attr);
        if (rc) _exit(1);
        void *result = NULL;
        if (pthread_join(thread, &result)) _exit(1);
        _exit((int)(intptr_t)result);
    }
    sl_broker_parent(&supervisor);
    // Native injector/kernel helpers run on the same generous stack as the capture worker.
    // Threads share tracing ownership; main never exits before this supervisor thread joins.
    struct supervision s = {child, lock_fd};
    pthread_attr_t attr;
    pthread_t thread;
    if (pthread_attr_init(&attr)) {
        kill(child, SIGKILL);
        while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {}
        sl_broker_close(&supervisor); close(lock_fd); return 1;
    }
    int rc = pthread_attr_setstacksize(&attr, 2u * 1024u * 1024u);
    if (!rc) rc = pthread_create(&thread, &attr, supervise, &s);
    pthread_attr_destroy(&attr);
    if (rc) {
        kill(child, SIGKILL);
        while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {}
        sl_broker_close(&supervisor); close(lock_fd); return 1;
    }
    void *result = NULL;
    // A valid, joinable supervisor thread cannot be discarded while it may own the tracee.
    if (pthread_join(thread, &result)) for (;;) pause();
    return (int)(intptr_t)result;
}
#endif
