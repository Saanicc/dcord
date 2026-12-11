// SPDX-License-Identifier: GPL-3.0-only
// dcord-capture.elf: the wireless Go Live backend's helper. It borrows the console's own
// hardware H.264 encoder (Avcap2) directly from this process. Sequence, record layouts and
// ResourceArbitrator NIDs from ProsperoSunshine (github.com/Darkatek7/ProsperoSunshine),
// GPL-3.0-only, commit c324e5d. It
// sends the video over a loopback socket to the core (src/capture_bc.c, protocol in
// src/capture_proto.h). It starts no Remote Play client session, takes no controller and
// changes no display setting. Video only: the core captures the game's sound itself.
//
// Keep SDK calls in the loader's original process: fork invalidates its kernel helpers.
// Capture runs on a 2 MiB thread stack; a second thread requests cleanup after 15 s idle
// and exits the process after 25 s. Go Live has no total duration; CAP_STOP or EOF ends it.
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
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <time.h>
#include <unistd.h>

#include "capture_proto.h"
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
    INITIALIZE, TERMINATE, MODE, OPEN_VIDEO, START, STOP, CLOSE, HEADERS, KEYFRAME, READ_VIDEO,
    RA_REGISTER, RA_UNREGISTER, RA_REQUEST, RA_LIST, READ_VIDEO2, RESERVE_MEMORY, FREE_MEMORY, FUNCTION_COUNT
};
static const char *const symbols[FUNCTION_COUNT] = {
    "Initialize", "Terminate", "GetVideoOutMode", "OpenVideo", "Start", "Stop", "Close",
    "GetNonVclNalUnitStream", "RequestKeyFrame", "ReadVideo", "RA register", "RA unregister", "RA request", "RA list", "ReadVideo2", "reserve encoder memory", "free encoder memory"
};

struct progress { _Atomic int function; _Atomic uint64_t heartbeat_ms; };
static struct progress progress;
static _Atomic int quit;
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "signal cancellation must be lock-free");
static pthread_mutex_t log_mutex = PTHREAD_MUTEX_INITIALIZER;
static atomic_int watchdog_stop;

static uint64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

static void beat(void)
{
    atomic_store(&progress.heartbeat_ms, now_ms());
}

#define LOG_LIMIT (1024u * 1024u)
#ifndef LOG_PREV_PATH
#define LOG_PREV_PATH CAP_DIR "/logs/capture.prev.log"
#endif

static FILE *log_open(void)
{
    int fd = open(LOG_PATH, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_NONBLOCK, 0600);
    if (fd < 0) return NULL;
    FILE *file = fdopen(fd, "a");
    if (!file) close(fd);
    return file;
}

// The mutex covers the local file's lifetime; flock also serializes other processes.
static void log_write_locked(const char *line, int best_effort)
{
    int lock_fd = open(LOG_PATH ".lock", O_CREAT | O_RDWR | O_NOFOLLOW | O_NONBLOCK, 0600);
    if (lock_fd < 0) return;
    int rc;
    do { rc = flock(lock_fd, LOCK_EX | (best_effort ? LOCK_NB : 0)); }
    while (rc && errno == EINTR && !best_effort);
    if (rc) { close(lock_fd); return; }
    FILE *file = log_open();
    if (file) {
        struct stat st;
        if (!fstat(fileno(file), &st) && st.st_size + (off_t)strlen(line) > LOG_LIMIT) {
            int rotated = !rename(LOG_PATH, LOG_PREV_PATH);
            fclose(file);
            file = rotated ? log_open() : NULL;
        }
        if (file) { fputs(line, file); fclose(file); }
    }
    close(lock_fd);
}

static void log_write(const char *line)
{
    if (pthread_mutex_lock(&log_mutex)) return;
    log_write_locked(line, 0);
    pthread_mutex_unlock(&log_mutex);
}

static void log_vline(int best_effort, const char *fmt, va_list ap)
{
    char line[512], entry[600];
    vsnprintf(line, sizeof line, fmt, ap);
    snprintf(entry, sizeof entry, "[capture pid=%d ms=%llu] %s\n", getpid(), (unsigned long long)now_ms(), line);
    if (best_effort) {
        if (pthread_mutex_trylock(&log_mutex)) return;
        log_write_locked(entry, 1);
        pthread_mutex_unlock(&log_mutex);
        return;
    }
#ifndef CAPTURE_QUIET
    fputs(entry, stderr);
#endif
    log_write(entry);
}

static void log_line(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt); log_vline(0, fmt, ap); va_end(ap);
}

static void log_best_effort(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt); log_vline(1, fmt, ap); va_end(ap);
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
// watchdog would exit the process mid-session otherwise. After quit only the final error
// gets a short send (a stream message would eat cleanup's grace window).
#define FINAL_SEND_MS 200u
static int final_send;
static int net_send_raw(const uint8_t *p, size_t n)
{
    uint64_t begin = now_ms();
    while (n && !net_dead) {
        if (quit && !final_send) { net_dead = 1; break; }
        ssize_t w = send(net_fd, p, n, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (w > 0) { p += w; n -= (size_t)w; beat(); continue; }
        if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) { net_dead = 1; break; }
        if (now_ms() - begin > (quit ? FINAL_SEND_MS : SEND_STALL_MS)) { log_line("socket send stalled"); net_dead = 1; break; }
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
    // The core must learn why capture ended (e.g. a failed cleanup) even after a quit.
    final_send = s == CAP_ERROR;
    int rc = net_state_flags(s, 0, text);
    final_send = 0;
    return rc;
}

struct start_req { uint32_t selector, fps_flag, bitrate, width, height, fps, h265; };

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
            if (cap_parse_header(inbox, &h) ||
                (h.flags & ~(h.type == CAP_START ? CAP_START_H265 : 0)) || h.len > sizeof inbox - CAP_HEADER_BYTES) { net_dead = 1; return; }
            if (inbox_len < CAP_HEADER_BYTES + h.len) break;
            const uint8_t *p = inbox + CAP_HEADER_BYTES;
            if (h.type == CAP_STOP && !h.len) stop_requested = 1;
            else if (h.type == CAP_KEYFRAME && !h.len) key_requested = 1;
            else if (h.type == CAP_START && h.len == 24 && start && !*got_start) {
                start->selector = cap_get32(p), start->fps_flag = cap_get32(p + 4);
                start->bitrate = cap_get32(p + 8), start->width = cap_get32(p + 12);
                start->height = cap_get32(p + 16), start->fps = cap_get32(p + 20);
                start->h265 = !!(h.flags & CAP_START_H265);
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
    if (net_send(CAP_HELLO, 0, hello, sizeof hello)) { net_close(); return -1; }
    return 0;
}

// ---- Annex-B checks (derived from the PoC's record_file.c) ---------------------------------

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

// The block carries 64-bit sizes; reject malformed lengths before copying any NAL.
static int headers_annexb(const uint8_t *h, size_t n, uint8_t *out, size_t cap, size_t *len, int h265)
{
    static const size_t orders[][3] = {{0x10, 0x98, 0x120}, {0x120, 0x10, 0x98}};
    const size_t *order = orders[!!h265];
    size_t used = 0;
    if (n < 0x1a8) return -1;
    for (unsigned i = 0; i < 3; i++) {
        uint64_t count;
        memcpy(&count, h + order[i], sizeof count);
        if (count > 0x80 || (!h265 && i < 2 && count < (i ? 2u : 5u)) ||
            (count && (cap < used || count + 4 > cap - used))) return -1;
        if (h265 && count < 2) return -1;
        if (!count) continue;
        const uint8_t *nal = h + order[i] + 8;
        if (h265 && ((nal[0] & 0x81) || (nal[1] & 0xf8) || !(nal[1] & 7) || (((unsigned)nal[0] >> 1) & 63u) != 32u + i)) return -1;
        if (!h265 && i < 2 && (nal[0] & 31) != (i ? 8 : 7)) return -1;
        memcpy(out + used, "\0\0\0\1", 4);
        memcpy(out + used + 4, nal, (size_t)count);
        used += (size_t)count + 4;
    }
    *len = used;
    return 0;
}

// ---- local encoder and arbitrator --------------------------------------------------------

#define RESOURCE 180
#define RECORD_CAPACITY 0x300
#define OPEN_BUSY 0x81950008u
#define CAPTURE_STUCK 0xffffffffu
#define START_LAYOUT_ERROR 0x80c78000u
#define LAYOUT_CACHE_PATH CAP_DIR "/capture-layout"
#ifndef RA_GRANT_MS
#define RA_GRANT_MS 6000u
#endif
#ifndef OPEN_BUSY_MS
#define OPEN_BUSY_MS 4000u
#endif
#ifndef OPEN_RETRY_US
#define OPEN_RETRY_US 40000u
#endif

struct avcap_api {
    int (*reg)(int, void *, void *);
    int (*unreg)(int);
    int (*request)(int, const char *, void *, int);
    int (*list)(int32_t *);
    int (*init)(void);
    int (*terminate)(void);
    int (*mode)(int *);
    int (*open_video)(intptr_t *, const void *, uint8_t);
    int (*start)(intptr_t);
    int (*stop)(intptr_t);
    int (*close)(intptr_t);
    int (*headers)(intptr_t, void *);
    int (*keyframe)(intptr_t);
    int (*read)(intptr_t, void *, size_t, void *, uint32_t);
    int (*read2)(intptr_t, void *, size_t, void *, uint32_t);
    int (*reserve_memory)(const void *, void *, void *);
    int (*free_memory)(void *, void *);
};
static struct avcap_api avcap;
static uint32_t firmware_sdk;
static int api_state;
static atomic_int granted, refused, revoked, refused_value;
static const int layout_shifts[] = {0, 8, -0x18, -0x20, 0x10, -8, -0x10, 0x18, 0x20, -0x28, -0x30, -0x38, -0x40};
struct layout_cache { uint32_t firmware; int32_t shift; };
static struct layout_cache winner;
static int have_winner;
// Candidate budget belongs to Go Live, not each recovery. Busy repeats use the same candidate.
static unsigned layout_attempts;
// The layout that opened this session; saved only once a real picture (first IDR) came from it.
static int opened_shift, opened_by_discovery;

struct capture {
    intptr_t video;
    uint64_t startup_deadline;
    int cleaning, had_grant, mode_valid;
    int initialized, registered, requested, opened, started, cleanup_failed;
    int has_memory;
    uint8_t memory[0x40];
    uint32_t output_mode, final_mode, last_mode;
};
struct session_result {
    uint64_t begin_ms, last_video_ms;
    unsigned frames;
    uint32_t api_error, initial_mode, final_mode, stable_mode;
    int cleanup_ok, paused_display;
    char why[100];
};
static struct session_result segment;

static void put32(uint8_t *p, size_t at, uint32_t n) { memcpy(p + at, &n, 4); }
static void put64(uint8_t *p, size_t at, uint64_t n) { memcpy(p + at, &n, 8); }
static int owned(void) { return atomic_load(&granted) && !atomic_load(&revoked); }
static int cancelled(void)
{
    net_poll(NULL, &(int){1}, 0);
    return quit || net_dead || stop_requested;
}
static int call_done(int rc) { progress.function = 0; beat(); return rc; }
#define AVCALL(id, field, ...) ((void)(progress.function = (id) + 1), call_done(avcap.field(__VA_ARGS__)))

static int resource_event(int id, int event, const uint8_t *data)
{
    if (id != RESOURCE) return 0;
    if (event == 1 && data) {
        atomic_store(&granted, data[0] == 1);
        if (data[0] != 1) { atomic_store(&refused_value, data[0]); atomic_store(&refused, 1); }
    }
    if (event == 2) { atomic_store(&revoked, 1); atomic_store(&granted, 0); }
    return 0;
}

static uint32_t firmware_select(uint32_t kernel_fw, uint32_t sdk, size_t sdk_len, int sdk_rc)
{
    return kernel_fw ? kernel_fw : !sdk_rc && sdk_len == sizeof sdk ? sdk : 0;
}

#ifdef SL_PS5
typedef int (*load_fn)(const char *, size_t, const void *, uint32_t, void *, int *);
static uint32_t module(load_fn load, const char *name)
{
    uint32_t h = 0;
    if (!kernel_dynlib_handle(-1, name, &h) && h) return h;
    char path[128];
    int result = -1;
    snprintf(path, sizeof path, "/system/common/lib/%s", name);
    int rc = load(path, 0, NULL, 0, NULL, &result);
    log_line("load %s rc=%#x result=%#x", name, rc, result);
    int lookup = kernel_dynlib_handle(-1, name, &h);
    if (lookup || !h) {
        log_line("module %s failed: handle lookup after load rc=%#x handle=%#x load_rc=%#x result=%#x", name, lookup, h, rc, result);
        return 0;
    }
    return h;
}
#endif

static int resolve_api(void)
{
    if (api_state) {
        if (api_state < 0) log_line("Avcap2 resolver: previous resolution failed; refusing cached failure");
        return api_state > 0 ? 0 : -1;
    }
    api_state = -1;
#ifdef SL_PS5
    load_fn load = NULL;
    const char *kernels[] = {"libkernel_web.sprx", "libkernel_sys.sprx", "libkernel.sprx"};
    for (unsigned i = 0; i < 3 && !load; i++) {
        uint32_t h = 0;
        if (!kernel_dynlib_handle(-1, kernels[i], &h) && h)
            load = (load_fn)kernel_dynlib_dlsym(-1, h, "sceKernelLoadStartModule");
    }
    if (!load) { log_line("Avcap2 resolver: no sceKernelLoadStartModule in libkernel_web, libkernel_sys or libkernel"); return -1; }
    if (!module(load, "libSceIpmi.sprx")) return -1;
    uint32_t av = module(load, "libSceAvcap2.sprx"), ra = module(load, "libSceResourceArbitrator.sprx");
    if (!av || !ra) return -1;
    static const char *const nids[] = {"kJvjeet+f9I", "LqmYZGB-UEQ", "CYjfezkWcaE", "fBX+DBOwNis"};
    static const struct { uint32_t fw, offsets[4]; } known[] = {
        {0x13000000u, {0xdb0, 0xee0, 0x10b0, 0x11f0}},
        {0x10200000u, {0xde0, 0xfe0, 0x1220, 0x1360}},
    };
    intptr_t base = kernel_dynlib_mapbase_addr(-1, ra);
    if (!base) { log_line("Avcap2 resolver: no map base for libSceResourceArbitrator handle=%#x", ra); return -1; }
    const uint32_t *table = NULL;
    for (unsigned i = 0; i < 2; i++) if (known[i].fw == (firmware_sdk & 0xffff0000u)) table = known[i].offsets;
    void *fn[4];
    for (unsigned i = 0; i < 4; i++) {
        intptr_t at = kernel_dynlib_resolve(-1, ra, nids[i]), rel = at - base;
        uint32_t nid = at && rel > 0 && rel < 0x100000 ? (uint32_t)rel : 0;
        uint32_t fallback = table ? table[i] : 0;
        log_line("ra %s nid=%s offset=%#x table=%#x", symbols[RA_REGISTER + i], nids[i], nid, fallback);
        if (nid && fallback && nid != fallback) {
            log_line("ra %s NID %s offset=%#x table=%#x disagree; refusing", symbols[RA_REGISTER + i], nids[i], nid, fallback);
            return -1;
        }
        if (!nid && !fallback) {
            log_line("ra %s NID %s missing: offset=%#x table=%#x; refusing", symbols[RA_REGISTER + i], nids[i], nid, fallback);
            return -1;
        }
        fn[i] = (void *)(base + (nid ? nid : fallback));
    }
    avcap.reg = fn[0]; avcap.unreg = fn[1]; avcap.request = fn[2]; avcap.list = fn[3];
#define SYM(field, name) do { avcap.field = (void *)kernel_dynlib_dlsym(-1, av, name); \
    if (!avcap.field) { log_line("missing %s", name); return -1; } } while (0)
    SYM(init, "sceAvcap2Initialize"); SYM(terminate, "sceAvcap2Terminate");
    SYM(mode, "sceAvcap2GetVideoOutMode"); SYM(open_video, "sceAvcap2OpenVideo");
    SYM(start, "sceAvcap2Start"); SYM(stop, "sceAvcap2Stop"); SYM(close, "sceAvcap2Close");
    SYM(headers, "sceAvcap2GetNonVclNalUnitStream"); SYM(keyframe, "sceAvcap2RequestKeyFrame");
    SYM(read, "sceAvcap2ReadVideo");
    // Optional for AVC: missing HEVC exports fail only an HEVC session.
    avcap.read2 = (void *)kernel_dynlib_dlsym(-1, av, "sceAvcap2ReadVideo2");
    avcap.reserve_memory = (void *)kernel_dynlib_resolve(-1, av, "yN0w4tWivqs");
    avcap.free_memory = (void *)kernel_dynlib_resolve(-1, av, "96UQhNnBlxc");
#undef SYM
    api_state = 1;
#else
    log_line("Avcap2 resolver unavailable in host build");
#endif
    return api_state > 0 ? 0 : -1;
}

static int record_shift(uint32_t fw)
{
    if (fw < 0x10000000u) return -0x20;
    if (fw < 0x11000000u) return -0x18;
    return fw >= 0x13400000u && fw < 0x14000000u ? 8 : 0;
}
static int valid_shift(int shift)
{
    for (unsigned i = 0; i < sizeof layout_shifts / sizeof *layout_shifts; i++)
        if (layout_shifts[i] == shift) return 1;
    return 0;
}
static size_t build_config(uint8_t *p, int shift, uint32_t mode, const struct start_req *r)
{
    static const struct { size_t at; uint64_t size; } headers[] = {
        {0, 0x2e0}, {8, 0x28}, {0x30, 0x58}, {0x38, 0x18}, {0x50, 0x10}, {0x88, 0x30},
        {0xb8, 0xe0}, {0xc0, 0x20}, {0xe0, 0x20}, {0x100, 0x20}, {0x120, 0x18},
        {0x1e8, 0xf8}, {0x1f0, 0x28}, {0x218, 0x88}, {0x2a8, 0x10}
    };
    memset(p, 0, RECORD_CAPACITY);
    for (unsigned i = 0; i < sizeof headers / sizeof *headers; i++) {
        size_t at = headers[i].at;
        if (shift < 0 && at > 0xb8 && at < 0x198) continue;
        put64(p, at >= 0x198 ? (size_t)((ptrdiff_t)at + shift) : at,
              at == 0 || at == 0xb8 ? (uint64_t)((int)headers[i].size + shift) : headers[i].size);
    }
    put32(p, 0x14, 2); put32(p, 0x18, r->selector); put32(p, 0x1c, r->fps_flag);
    put32(p, 0x28, RESOURCE); put32(p, 0x94, r->fps * 10);
    if (shift >= 0) {
        put32(p, 0xc8, r->bitrate); put32(p, 0xcc, r->bitrate);
        put32(p, 0xd0, (uint32_t)((uint64_t)r->bitrate * 1001 / (r->fps * 1000u)));
    } else {
        uint32_t qp = r->bitrate >= 20000000u ? 21 : r->bitrate >= 12000000u ? 24 : r->bitrate >= 8000000u ? 27 : 30;
        size_t at = shift == -0x20 ? 0xac : 0xc4;
        put32(p, at, qp); put32(p, at + 4, qp + 4);
    }
    put32(p, (size_t)(0x2a0 + shift), mode); put32(p, (size_t)(0x2a4 + shift), 2);
    put32(p, (size_t)(0x2b0 + shift), 1); p[0x2b4 + shift] = 1;
    if (r->h265 && cap_hardware_h265(firmware_sdk)) {
        // FW13 full Remote Play config; HEVC Main, 8-bit SDR. No layout discovery.
        put32(p, 0x24, 1);
        put32(p, 0x44, 1); put32(p, 0x48, 1); p[0x58] = 1;
        put32(p, 0x5c, 9); put64(p, 0x60, 0x18); p[0x68] = 1;
        put32(p, 0x98, 1); put32(p, 0xd4, 35); put32(p, 0xd8, 0x33);
        p[0x108] = 1; put32(p, 0x10c, r->selector == 4 ? 0x60000 : 0x40000);
        p[0x128] = 1; put32(p, 0x12c, 0x19); put64(p, 0x188, 0x10);
        p[0x190] = 1; put32(p, 0x194, 1);
        memset(p + 0x220, 0xff, 0x80);
        put64(p, 0x2b8, 0x10); put32(p, 0x2c0, 1); put32(p, 0x2c4, 0x6e);
    }
    return (size_t)(0x2e0 + shift);
}

static void cache_load(void)
{
    have_winner = 0;
    int fd = open(LAYOUT_CACHE_PATH, O_RDONLY | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0) return;
    struct stat st;
    struct layout_cache hint;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size == sizeof hint &&
        read(fd, &hint, sizeof hint) == sizeof hint && hint.firmware == firmware_sdk && valid_shift(hint.shift)) {
        winner = hint; have_winner = 1;
    }
    close(fd);
}
static void cache_save(int shift)
{
    winner = (struct layout_cache){firmware_sdk, shift}; have_winner = 1;
    int fd = open(LAYOUT_CACHE_PATH ".tmp", O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_NONBLOCK, 0600);
    if (fd < 0) return;
    struct stat st;
    int ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && write(fd, &winner, sizeof winner) == sizeof winner;
    close(fd);
    if (ok) rename(LAYOUT_CACHE_PATH ".tmp", LAYOUT_CACHE_PATH);
    else unlink(LAYOUT_CACHE_PATH ".tmp");
}

static int mode_paused(uint32_t mode) { return !mode || (mode == 0x40 && !ALLOW_MODE_40); }

static int read_mode(struct capture *c, uint32_t *mode)
{
    if (!c->cleaning && c->requested && !owned()) return -1;
    int output = 0;
    int rc = AVCALL(MODE, mode, &output);
    *mode = (uint32_t)output;
    if (!rc && !c->cleaning) {
        c->last_mode = *mode;
        c->mode_valid = 1;
    }
    return rc || (!c->cleaning && c->requested && !owned()) ? -1 : 0;
}

// Poll the existing output-mode query every 100 ms for at most budget_ms; three equal nonzero
// readings are stable. Seeing mode 0 or blocked 0x40 returns immediately so the caller
// enters the indefinite pause path instead of timing out during a display switch.
static int wait_stable_mode(struct capture *c, uint32_t *stable, unsigned budget_ms)
{
    uint64_t deadline = now_ms() + budget_ms;
    uint32_t previous = 0;
    unsigned equal = 0;
    log_line("WAIT_STABLE (%u ms, three nonzero equal samples)", budget_ms);
    while (!quit && !net_dead && !stop_requested && (!c->requested || owned()) && now_ms() < deadline) {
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
    log_line("HDMI output unavailable or blocked; pausing capture until a usable mode stabilizes");
    while (!quit && !net_dead && !stop_requested && (!c->requested || owned())) {
        uint64_t now = now_ms();
        c->startup_deadline = now + START_WAIT_MS;
        if (!last_beat || now - last_beat >= PAUSE_HEARTBEAT_MS) {
            if (net_state_flags(CAP_RECOVERING, CAP_PAUSED, "")) { return -1; }
            last_beat = now;
        }
        uint32_t sample = 0;
        if (read_mode(c, &sample)) { return -1; }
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
    return -1;
}

static void why(const char *text);

static int acquire(struct capture *c)
{
    atomic_store(&granted, 0); atomic_store(&refused, 0); atomic_store(&revoked, 0); atomic_store(&refused_value, -1);
    for (unsigned attempt = 0;; attempt++) {
        if (cancelled() || now_ms() >= c->startup_deadline) return -1;
        int32_t active[32] = {0};
        if (AVCALL(RA_LIST, list, active)) return -1;
        int listed = 0;
        for (unsigned i = 0; i < 32; i++) if (active[i] == RESOURCE) listed = 1;
        if (!listed) break;
        if (attempt == 40) { log_line("resource 180 still active after 800 ms"); return -1; }
        usleep(20000); beat();
    }
    if (AVCALL(RA_REGISTER, reg, RESOURCE, (void *)resource_event, NULL)) return -1;
    c->registered = 1;
    if (cancelled() || now_ms() >= c->startup_deadline) return -1;
    c->requested = 1;
    int rc = AVCALL(RA_REQUEST, request, RESOURCE, "RUNNING", NULL, getpid());
    log_line("RA RUNNING rc=%#x", rc);
    if (rc < 0) return -1;
    uint64_t until = now_ms() + RA_GRANT_MS;
    while (!owned() && !atomic_load(&refused) && !atomic_load(&revoked) && now_ms() < until && now_ms() < c->startup_deadline) {
        if (cancelled()) return -1;
        usleep(10000); beat();
    }
    if (!owned()) {
        log_line("RA outcome=%s value=%d", atomic_load(&revoked) ? "revoked" : atomic_load(&refused) ? "refused" : "timeout",
                 atomic_load(&refused_value));
        return -1;
    }
    if (cancelled() || !owned() || now_ms() >= c->startup_deadline) return -1;
    c->had_grant = 1;
    return 0;
}

static void cleanup(struct capture *c)
{
    c->cleaning = 1;
#define CLEAN(flag, id, field, ...) do { if (c->flag) { \
    int rc = AVCALL(id, field, __VA_ARGS__); log_line("%s rc=%#x", symbols[id], rc); \
    if (rc < 0 || (id == RA_UNREGISTER && rc)) { c->cleanup_failed = 1; } c->flag = 0; } } while (0)
    CLEAN(started, STOP, stop, c->video);
    CLEAN(opened, CLOSE, close, c->video);
    // Reference order: Close -> free Memory Mode1 -> Terminate, even after failures.
    CLEAN(has_memory, FREE_MEMORY, free_memory, c->memory, c->memory + 0x20);
    if (c->output_mode) {
        uint32_t after = 0;
        if (read_mode(c, &after)) log_line("HDMI mode before=0x%x after=unavailable", c->output_mode);
        else { c->final_mode = after; log_line("HDMI mode before=0x%x after=0x%x", c->output_mode, after); }
    }
    c->output_mode = 0;
    CLEAN(initialized, TERMINATE, terminate);
    CLEAN(requested, RA_REQUEST, request, RESOURCE, "STOP", NULL, getpid());
    CLEAN(registered, RA_UNREGISTER, unreg, RESOURCE);
#undef CLEAN
    c->video = 0; c->cleaning = c->had_grant = c->mode_valid = 0;
}

static int measured_layout(void)
{
    static const uint32_t firmware[] = {0x13000000u, 0x10200000u};
    for (unsigned i = 0; i < sizeof firmware / sizeof *firmware; i++)
        if ((firmware_sdk & 0xffff0000u) == firmware[i]) return 1;
    return 0;
}

static int layout_error(uint32_t rc, int start)
{
    return start ? rc == START_LAYOUT_ERROR : (rc == OPEN_BUSY && !measured_layout()) || rc == 0x81950001u || rc == 0x80c70010u;
}

// A failed service session is fully released before another record is tried.
static int open_layout(struct capture *c, const struct start_req *req, int paused,
                       uint8_t *annexb, size_t *annexb_len, uint32_t *mode)
{
    int plan[15], count = 0;
    if (req->h265) {
        // Fixed measured FW13 layout. Do not consult the AVC cache or candidate list.
        plan[count++] = 0;
    } else {
        if (have_winner) plan[count++] = winner.shift;
        int table = record_shift(firmware_sdk);
        if (!count || plan[0] != table) plan[count++] = table;
        for (unsigned i = 0; i < sizeof layout_shifts / sizeof *layout_shifts; i++) {
            int seen = 0;
            for (int j = 0; j < count; j++) if (plan[j] == layout_shifts[i]) seen = 1;
            if (!seen) plan[count++] = layout_shifts[i];
        }
    }
    for (int candidate = 0; candidate < count; candidate++) {
        if (candidate && layout_attempts >= 12) break;
        if (cancelled()) return -1;
        if (now_ms() >= c->startup_deadline) { why("The encoder did not open in time. Try again."); return -1; }
        if (!c->initialized) {
            if (AVCALL(INITIALIZE, init)) { why("The encoder could not initialize."); return -1; }
            c->initialized = 1;
        }
        if (paused) {
            if (wait_mode_resume(c, mode)) { why("The display mode could not be checked."); return -1; }
        } else {
            uint64_t now = now_ms();
            uint64_t left = c->startup_deadline > now ? c->startup_deadline - now : 0;
            unsigned budget = left < MODE_WAIT_MS ? (unsigned)left : MODE_WAIT_MS;
            if (wait_stable_mode(c, mode, budget)) {
                why(now_ms() >= c->startup_deadline ? "The encoder did not open in time. Try again." : "The display is changing. Try again.");
                return -1;
            }
        }
        if (mode_paused(*mode) && wait_mode_resume(c, mode)) { why("The display mode could not be checked."); return -1; }
        if (acquire(c)) {
            why(now_ms() >= c->startup_deadline ? "The encoder did not open in time. Try again." : "The encoder resource was not granted.");
            return -1;
        }
        c->output_mode = segment.initial_mode = *mode;
        log_line("HDMI output mode=0x%x; display settings will not be changed", *mode);
        uint8_t record[RECORD_CAPACITY];
        size_t size = build_config(record, plan[candidate], *mode, req);
        if (req->h265) {
            if (!cap_hardware_h265(firmware_sdk) || !avcap.read2 || !avcap.reserve_memory || !avcap.free_memory) {
                why(CAP_HEVC_ERROR); return -1;
            }
            uint8_t request[0x90] = {0};
            put64(request, 0, sizeof request);
            memcpy(request + 8, record + 8, 0x28);
            memcpy(request + 0x30, record + 0x30, 0x58);
            put64(record, 0x198, 0x50); put32(record, 0x1a0, 1);
            int rc = AVCALL(RESERVE_MEMORY, reserve_memory, request, record + 0x1a8, record + 0x1c8);
            if (rc) { why(CAP_HEVC_ERROR); return -1; }
            memcpy(c->memory, record + 0x1a8, sizeof c->memory);
            c->has_memory = 1;
            // Reserve as late as possible. All subsequent exits go through cleanup.
        }
        int rc = 0, failed_at_start = 0;
        layout_attempts++;
        uint64_t open_begin = now_ms(), busy_until = open_begin + OPEN_BUSY_MS;
        unsigned attempts = 0;
        int saw_busy = 0, aborted = 0;
        for (;;) {
            if (cancelled() || !owned()) { aborted = 1; break; }
            uint64_t before = now_ms();
            if (!candidate && attempts && before >= busy_until) break;
            if (before >= c->startup_deadline) {
                if ((uint32_t)rc == OPEN_BUSY) break;
                if (!attempts) { why("The encoder did not open in time. Try again."); return -1; }
                goto no_layout;
            }
            attempts++;
            rc = AVCALL(OPEN_VIDEO, open_video, &c->video, record, 0);
            if (attempts == 1 || (uint32_t)rc != OPEN_BUSY) // busy repeats are summed up below
                log_line("layout: shift %+d record 0x%x OpenVideo rc=0x%08x", plan[candidate], (unsigned)size, (uint32_t)rc);
            if ((uint32_t)rc != OPEN_BUSY || candidate) break;
            saw_busy = 1;
            uint64_t now = now_ms(), until = busy_until < c->startup_deadline ? busy_until : c->startup_deadline;
            if (now >= until) break;
            uint64_t left_us = (until - now) * 1000u;
            usleep((useconds_t)(left_us < OPEN_RETRY_US ? left_us : OPEN_RETRY_US)); beat();
            if (cancelled() || !owned()) { aborted = 1; break; }
            if (now_ms() >= until) break;
            if (read_mode(c, mode)) {
                if (owned()) why("The display mode could not be checked.");
                aborted = 1; break;
            }
            if (mode_paused(*mode)) {
                segment.stable_mode = *mode;
                segment.paused_display = 1;
                net_state_flags(CAP_RECOVERING, CAP_PAUSED, "");
                aborted = 1; break;
            }
            put32(record, (size_t)(0x2a0 + plan[candidate]), *mode);
            if (now_ms() >= until) break;
        }
        if (saw_busy)
            log_line("OpenVideo busy: %u retries in %llu ms; rc=0x%08x", attempts - 1,
                     (unsigned long long)(now_ms() - open_begin), (uint32_t)rc);
        if (aborted) return -1;
        if (!candidate && (uint32_t)rc == OPEN_BUSY && measured_layout()) {
            why("The console's encoder is busy. Try again.");
            return -1;
        }
        if (!rc) {
            c->output_mode = segment.initial_mode = *mode;
            c->opened = 1;
            if (cancelled() || !owned() || now_ms() >= c->startup_deadline) return -1;
            rc = AVCALL(START, start, c->video);
            failed_at_start = 1;
            log_line("layout: shift %+d record 0x%x Start rc=0x%08x", plan[candidate], (unsigned)size, (uint32_t)rc);
            if (!rc) {
                c->started = 1;
                for (unsigned i = 0; i < 20; i++) {
                    if (cancelled() || !owned()) return -1;
                    if (now_ms() >= c->startup_deadline) { why("The encoder gave no picture headers."); return -1; }
                    uint8_t headers[0x1a8] = {0};
                    put64(headers, 0, sizeof headers);
                    int hrc = AVCALL(HEADERS, headers, c->video, headers);
                    if (hrc) {
                        rc = hrc;
                        if (candidate || (uint32_t)rc == CAPTURE_STUCK) goto next_candidate;
                        why("The encoder gave no picture headers."); return -1;
                    }
                    if (!headers_annexb(headers, sizeof headers, annexb, 512, annexb_len, req->h265)) {
                        if (!owned() || cancelled()) return -1;
                        if (now_ms() >= c->startup_deadline) {
                            if (candidate) goto no_layout;
                            why("The encoder gave no picture headers."); return -1;
                        }
                        opened_shift = plan[candidate];
                        opened_by_discovery = candidate > 0;
                        return 0;
                    }
                    usleep(50000); beat();
                }
                if (candidate) goto next_candidate;
                why("The encoder gave no picture headers."); return -1;
            }
        }
next_candidate:
        if (req->h265) { why(CAP_HEVC_ERROR); return -1; }
        if ((uint32_t)rc == CAPTURE_STUCK) {
            log_line("encoder answers 0xffffffff: capture path stuck, only a console restart frees it");
            break;
        }
        if (!owned() || cancelled()) return -1;
        if (!candidate && !layout_error((uint32_t)rc, failed_at_start)) break;
        cleanup(c);
        if (c->cleanup_failed) return -1;
        paused = 0;
    }
no_layout:
    log_line("layout: no shift worked on firmware 0x%08x", firmware_sdk);
    why("The console's encoder would not open.");
    return -1;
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

// One capture session: acquire the resource, open the encoder, stream until the core stops it or something
// fails, then tear everything down. `reopens` bounds encoder retries in a stable mode at each
// qualifying fault (RECOVERY.md); `paused` carries an active display pause across session
// re-entry so transitional mode zero or changing modes cannot time out startup before resuming.
static enum session_end capture_session(const struct start_req *req,
                                        const struct recovery_window *reopens, int paused)
{
    memset(&segment, 0, sizeof segment);
    struct capture c = {.startup_deadline = now_ms() + START_WAIT_MS};
    uint8_t *frame = NULL;
    int first_idr = 0, may_recover = 0, resource_lost = 0;
    int64_t window_gap = 0, last_read_us = 0;
    size_t window_max = 0, window_idr = 0;
    unsigned gaps[CAP_GAP_BUCKETS] = {0};
    enum session_end end = SESS_FAILED;
    uint8_t annexb[512];
    size_t annexb_len = 0;

    uint32_t mode = 0;
    if (resolve_api()) { why(req->h265 ? CAP_HEVC_ERROR : "Capture could not start."); goto done; }
    if (open_layout(&c, req, paused, annexb, &annexb_len, &mode)) {
        if (req->h265 && !cancelled()) snprintf(segment.why, sizeof segment.why, "%s", CAP_HEVC_ERROR);
        goto done;
    }
    if (!req->h265 && capture_h264_timing(annexb, &annexb_len, sizeof annexb, req->fps)) {
        why("The encoder gave unsupported picture timing.");
        goto done;
    }
    uint8_t profile[16];
    cap_put32(profile, req->width); cap_put32(profile + 4, req->height);
    cap_put32(profile + 8, req->fps); cap_put32(profile + 12, mode);
    if (net_send(CAP_PROFILE, 0, profile, sizeof profile) ||
        net_send(CAP_HEADERS, 0, annexb, (uint32_t)annexb_len)) goto done;
    frame = malloc(CAP_HEADER_BYTES + FRAME_CAP);
    if (!frame || cancelled() || !owned() || AVCALL(KEYFRAME, keyframe, c.video)) goto done;
    net_poll(NULL, &(int){1}, 0);
    if (quit || net_dead || stop_requested || now_ms() >= c.startup_deadline) goto done;
    segment.begin_ms = now_ms();
    uint64_t last_key = segment.begin_ms, next_mode = segment.begin_ms;
    uint64_t last_picture = segment.begin_ms;
    uint32_t observed_mode = c.output_mode;
    unsigned mode_misses = 0;
    int read_nothing = 0;
    while (!quit && !net_dead && !stop_requested) {
        net_poll(NULL, &(int){1}, 0);
        if (net_dead || stop_requested) break;
        if (!owned()) {
            goto done;
        }
        if (now_ms() >= next_mode) {
            uint32_t current = 0;
            int mode_ok = read_mode(&c, &current) == 0;
            next_mode = now_ms() + MODE_POLL_MS;
            if (!mode_ok) {
                if (!owned()) goto done;
                if (++mode_misses >= 3) {
                    why("The display mode could not be checked."); goto done;
                }
                log_line("output mode query missed (%u of 3); picture reads continue", mode_misses);
            } else {
                mode_misses = 0;
                if (mode_paused(current)) {
                    log_line("output mode changed to 0x%x; pausing capture", current);
                    segment.paused_display = 1;
                    segment.stable_mode = current;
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
            if (cancelled() || !owned() || AVCALL(KEYFRAME, keyframe, c.video)) goto done;
        }
        // No IDR yet after a second: ask again. No picture in ten: the encoder is not working.
        if (!first_idr && now_ms() - last_key >= 1000) {
            if (now_ms() - segment.begin_ms > NO_PICTURE_MS) { why("The encoder produced no picture."); goto done; }
            last_key = now_ms();
            if (cancelled() || !owned() || AVCALL(KEYFRAME, keyframe, c.video)) goto done;
        }
        if (now_ms() - last_picture >= NO_PICTURE_MS) {
            if (read_nothing) {
                segment.api_error = 0x81950002u;
                may_recover = segment.frames && recovery_allowed(reopens, now_ms());
                if (may_recover) net_state(CAP_RECOVERING, "");
                if (!wait_stable_mode(&c, &segment.stable_mode, MODE_WAIT_MS) && mode_paused(segment.stable_mode))
                    segment.paused_display = 1;
            }
            why("The picture stopped."); goto done;
        }
        if (cancelled() || !owned()) goto done;
        uint8_t desc[0x88] = {0};
        put64(desc, 0, req->h265 ? 0x88 : 0x70);
        int n = req->h265 ? AVCALL(READ_VIDEO2, read2, c.video, frame + CAP_HEADER_BYTES, FRAME_CAP, desc, 1) :
                            AVCALL(READ_VIDEO, read, c.video, frame + CAP_HEADER_BYTES, FRAME_CAP, desc, 1);
        if (!owned()) {
            goto done;
        }
        read_nothing = (uint32_t)n == 0x81950002u;
        if (read_nothing) {
            usleep(1000);
            continue;
        }
        if (n < 0 || (unsigned)n > FRAME_CAP) {
            log_line("ReadVideo failed: 0x%llx", (unsigned long long)n);
            if (n < 0) segment.api_error = (uint32_t)n;
            // Only the observed API error is a recovery candidate. Oversize frames, unknown
            // errors never are.
            if (recoverable_read_error(segment.api_error)) {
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
        uint8_t *au = frame + CAP_HEADER_BYTES;
        if (!annexb_ok(au, (size_t)n)) { log_line("invalid frame (not Annex-B)"); why("The encoder sent a bad picture."); goto done; }
        const int idr = req->h265 ? cap_video_key(au, (size_t)n, 1) : has_nal(au, (size_t)n, 5);
        if (!first_idr && !idr) continue; // wait for the first IDR; nothing earlier is decodable
        if (!first_idr) {
            log_line("first idr: %zu bytes", (size_t)n);
            if (n < 3000) log_line("warning: picture may be black; send this log");
            // A discovered layout is remembered only once it gave a real picture: a wrong record the
            // service happened to accept must not stick to this console.
            else if (!req->h265 && (!have_winner || winner.shift != opened_shift)) {
                cache_save(opened_shift);
                if (opened_by_discovery)
                    log_line("layout: found shift %+d (record 0x%x) on firmware 0x%08x; please share this log",
                             opened_shift, 0x2e0u + (unsigned)opened_shift, firmware_sdk);
            }
            first_idr = 1;
            if (net_state(CAP_LIVE, "")) goto done;
        }
        size_t au_len = (size_t)n;
        if (!req->h265 && has_nal(au, au_len, 7) && capture_h264_timing(au, &au_len, FRAME_CAP, req->fps)) {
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
    if (c.registered && (c.had_grant || atomic_load(&revoked)) && !owned() && !cancelled()) {
        if (c.mode_valid && mode_paused(c.last_mode)) {
            if (!segment.paused_display && !segment.stable_mode) segment.stable_mode = c.last_mode;
            segment.paused_display = 1;
        }
        if (segment.paused_display) {
            net_state_flags(CAP_RECOVERING, CAP_PAUSED, "");
        } else {
            resource_lost = 1;
            may_recover = segment.frames && recovery_allowed(reopens, now_ms());
            if (!segment.stable_mode) segment.stable_mode = c.output_mode;
            snprintf(segment.why, sizeof segment.why, "The encoder resource was revoked.");
            if (may_recover) net_state(CAP_RECOVERING, "");
        }
    }
    free(frame);
    cleanup(&c);
    segment.final_mode = c.final_mode;
    segment.cleanup_ok = !c.cleanup_failed;
    if (!segment.cleanup_ok) snprintf(segment.why, sizeof segment.why, "Capture cleanup failed.");
    else if (!segment.why[0] && atomic_load(&revoked)) why("The encoder resource was revoked.");
    // A stop (the core's, or its disappearance, or ours) is the normal end whatever stopped
    // the setup; only a failed cleanup makes it a failure.
    if (end == SESS_STOPPED || quit || net_dead || stop_requested)
        return segment.cleanup_ok ? SESS_STOPPED : SESS_FAILED;
    if (segment.paused_display && segment.cleanup_ok)
        return SESS_PAUSED;
    if ((resource_lost || recoverable_read_error(segment.api_error)) && may_recover && segment.cleanup_ok &&
        segment.stable_mode && segment.frames)
        return mode_paused(segment.stable_mode) ? SESS_PAUSED : SESS_RECOVERABLE;
    return SESS_FAILED;
}

// The worker: connect, wait for the core's start, run the session, recover at most once.
static int helper_finish(int rc)
{
    atomic_store(&watchdog_stop, 1);
    return rc;
}

#ifndef RUN_CAPTURE_SESSION
#define RUN_CAPTURE_SESSION capture_session
#endif
static int helper_run(void)
{
    uint32_t kernel = 0, sdk = 0;
    size_t sdk_len = sizeof sdk;
    int sdk_rc = 0;
#ifdef SL_PS5
    sdk_rc = sysctlbyname("kern.sdk_version", &sdk, &sdk_len, NULL, 0);
    kernel = kernel_get_fw_version();
#else
    kernel = firmware_sdk;
#endif
    firmware_sdk = firmware_select(kernel, sdk, sdk_len, sdk_rc);
    log_line("fw: sdk=0x%08x kernel=0x%08x using=0x%08x", sdk, kernel, firmware_sdk);
    layout_attempts = 0;
    if (net_connect()) return helper_finish(1);
    struct start_req req = {0};
    int got = 0;
    for (uint64_t begin = now_ms(); !got && !net_dead && !quit && !stop_requested && now_ms() - begin < START_WAIT_MS;) {
        net_poll(&req, &got, 100);
        beat();
    }
    if (!got || stop_requested || quit) { net_close(); return helper_finish(stop_requested || quit ? 0 : 1); }
    const int sel_ok = (req.selector == 3 && req.width == 1280 && req.height == 720) ||
                       (req.selector == 4 && req.width == 1920 && req.height == 1080);
    if (!sel_ok || req.fps_flag > 1 || req.fps != (req.fps_flag ? 60u : 30u) || req.bitrate < 500000 || req.bitrate > 30000000) {
        log_line("refusing an unsupported profile");
        net_state(CAP_ERROR, "Unsupported capture profile.");
        net_close();
        return helper_finish(1);
    }
    if (req.h265 && !cap_hardware_h265(firmware_sdk)) { net_state(CAP_ERROR, CAP_HEVC_ERROR); net_close(); return helper_finish(1); }
    if (!firmware_sdk) { net_state(CAP_ERROR, "The console firmware could not be detected."); net_close(); return helper_finish(1); }
    if (!req.h265) cache_load(); // HEVC never even reads the AVC layout cache.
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
        enum session_end e = RUN_CAPTURE_SESSION(&req, &reopens, paused);
        if (e == SESS_STOPPED) { rc = 0; break; }
        if (e == SESS_PAUSED && !net_dead && !quit && !stop_requested) {
            paused = 1;
            log_line("paused for display switch; waiting to resume");
            if (segment.cleanup_ok && (quit || stop_requested || net_dead)) { rc = 0; break; }
            continue;
        }
        paused = 0;
        if (e == SESS_RECOVERABLE && !net_dead && !quit && !stop_requested) {
            unsigned recent = recovery_record(&reopens, now_ms());
            log_line("recovery %u of %d in a minute: fresh session (mode 0x%x)", recent, RECOVERY_MAX,
                     segment.stable_mode);
            if (segment.cleanup_ok && (quit || stop_requested || net_dead)) { rc = 0; break; }
            continue;
        }
        if (segment.cleanup_ok && (quit || stop_requested || net_dead)) { rc = 0; break; }
        net_state(CAP_ERROR, segment.why[0] ? segment.why : "Capture failed.");
        break;
    }
    net_close();
    log_line("helper done rc=%d", rc);
    return helper_finish(rc);
}

// ---- process: lock, worker and watchdog --------------------------------------------------

#ifndef WATCHDOG_SOFT_MS
#define WATCHDOG_SOFT_MS 15000u
#define WATCHDOG_HARD_MS 25000u
#define TERM_GRACE_MS 10000u
#endif
#ifndef WATCHDOG_EXIT
#define WATCHDOG_EXIT(status) _exit(status)
#endif
static int watchdog_state(uint64_t idle)
{
    return idle >= WATCHDOG_HARD_MS ? 2 : idle >= WATCHDOG_SOFT_MS ? 1 : 0;
}

// Read heartbeat before the clock and clamp future beats; from Booskazed's fork (6d50702).
static uint64_t idle_ms(uint64_t heartbeat, uint64_t now) { return now > heartbeat ? now - heartbeat : 0; }

static void *watchdog_run(void *unused)
{
    (void)unused;
    int cleanup_requested = 0;
    uint64_t cleanup_deadline = 0;
    while (!atomic_load(&watchdog_stop)) {
        const uint64_t heartbeat = atomic_load(&progress.heartbeat_ms), now = now_ms();
        int state = watchdog_state(idle_ms(heartbeat, now));
        if (!cleanup_requested && (quit || state >= 1)) {
            quit = 1;
            cleanup_requested = 1;
            cleanup_deadline = now + TERM_GRACE_MS;
            log_best_effort("watchdog requesting graceful cleanup");
        }
        if (state == 2 || (cleanup_requested && now >= cleanup_deadline)) {
            if (atomic_load(&watchdog_stop)) return NULL;
            int id = progress.function;
            log_best_effort("watchdog exiting capture process; stage=%s; encoder cleanup unconfirmed",
                     id > 0 && id <= FUNCTION_COUNT ? symbols[id - 1] : "local work");
            if (atomic_load(&watchdog_stop)) return NULL;
            // A wedged service call cannot safely be raced by Close/free on this thread.
            // Graceful cleanup was requested first; hard exit can leave Mode1 memory reserved
            // until reboot. Reserve only immediately before OpenVideo; free immediately after Close.
            WATCHDOG_EXIT(1);
            return NULL;
        }
        usleep(25000);
    }
    return NULL;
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
    if (lock_fd < 0) return 1;
    if (flock(lock_fd, LOCK_EX | LOCK_NB)) { close(lock_fd); return 1; }
    (void)rename(LOG_PATH, LOG_PREV_PATH);
    signal(SIGTERM, on_signal); signal(SIGINT, on_signal); signal(SIGPIPE, SIG_IGN);
    atomic_store(&progress.function, 0);
    atomic_store(&progress.heartbeat_ms, now_ms());
    atomic_store(&watchdog_stop, 0);
    pthread_attr_t attr;
    pthread_t watchdog, capture;
    int rc = pthread_attr_init(&attr);
    if (rc) goto done;
    rc = pthread_attr_setstacksize(&attr, 2u * 1024u * 1024u);
    if (!rc) rc = pthread_create(&watchdog, &attr, watchdog_run, NULL);
    if (rc) { pthread_attr_destroy(&attr); goto done; }
    // Start the watchdog first so a live capture thread always has a timeout bound.
    rc = pthread_create(&capture, &attr, worker, NULL);
    pthread_attr_destroy(&attr);
    if (rc) {
        atomic_store(&watchdog_stop, 1);
        if (pthread_join(watchdog, NULL)) _exit(1);
        goto done;
    }
    void *result = NULL;
    if (pthread_join(capture, &result)) _exit(1);
    atomic_store(&watchdog_stop, 1);
    if (pthread_join(watchdog, NULL)) _exit(1);
    rc = (int)(intptr_t)result;
done:
    close(lock_fd);
    return rc;
}
#endif
