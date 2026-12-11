// SPDX-License-Identifier: AGPL-3.0-or-later
// The wireless Go Live backend (src/broadcast.c + src/capture_bc.c + src/golive_opus.c) against a
// fake capture helper that replays a real console recording (tests/data/capture-720p30.*: the
// first twelve access units of a 720p30 game capture and half a second of its sound) over the
// real loopback protocol, and a fake game-audio source. The rest of the core is stubbed here.
#include <arpa/inet.h>
#include <assert.h>
#include <fcntl.h>
#include <errno.h>
#include <netinet/in.h>
#include <limits.h>
#include <opus.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "../src/broadcast.h"
#include "../src/capture_bc.h"
#include "../src/capture_proto.h"
#include "../src/console_user.h"

// ---- stubs for the rest of the core -----------------------------------------------------------

static _Atomic int call_on = 1, usb_on, rp_paired = -1;
static _Atomic int32_t fake_dummy_uid = -1, fake_fg_raw = 5, fake_eff_uid = 5, rp_used_flip_to = -1;
static _Atomic unsigned fallback_logs, rp_used_calls;
static int usb_probes;
static int usb_probe(void) { usb_probes++; return usb_on; }
static int pref_quality, pref_method, pref_bitrate, pref_h265, pref_rp_hevc = -1;
static int premium_type = -1;
int chat_premium_type(void) { return premium_type; }
static _Atomic unsigned stops_of_stream, alerts;
static char alert_text[160];

int32_t console_foreground_raw(void) { return fake_fg_raw; }
int32_t console_effective_user(void) { return fake_eff_uid; }
int32_t console_dummy_user(void) { return fake_dummy_uid; }
int console_is_dummy(int32_t uid) { return uid >= 0 && uid == fake_dummy_uid; }
uint32_t console_identity_generation(void) { return 1; }

void log_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void log_printf(const char *fmt, ...)
{
    if (strstr(fmt, "falling back to hardware encoder"))
        fallback_logs++;
    if (!getenv("VERBOSE"))
        return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}
int voice_wanted(void) { return call_on; }
int prefs_get(const char *key)
{
    return !strcmp(key, "golive_quality")   ? pref_quality
           : !strcmp(key, "golive_method")  ? pref_method
           : !strcmp(key, "golive_h265")    ? pref_h265
           : !strcmp(key, "golive_rp_hevc") ? (pref_rp_hevc < 0 ? pref_h265 : pref_rp_hevc) // -1: follow pref_h265
           : !strcmp(key, "golive_bitrate") ? pref_bitrate
                                            : 0;
}
int32_t rp_used(void)
{
    rp_used_calls++;
    int32_t cur = rp_paired;
    int32_t flip = atomic_exchange(&rp_used_flip_to, -1);
    if (flip >= 0)
        rp_paired = flip;
    return cur;
}
void stream_stop(void) { stops_of_stream++; }
void app_alert(const char *context, const char *text, const char *icon, int urgent)
{
    (void)icon, (void)urgent;
    snprintf(alert_text, sizeof alert_text, "%s: %s", context, text);
    alerts++;
}
int tls_random(void *unused, unsigned char *out, size_t len)
{
    (void)unused;
    FILE *f = fopen("/dev/urandom", "rb");
    assert(f && fread(out, 1, len, f) == len);
    fclose(f);
    return 0;
}

// The shared game sound: the recording's PCM, handed over in 1024-frame records once released.
static int16_t *pcm16;
static size_t pcm_frames, pcm_pos;
static _Atomic int ga_go, ga_acquired, ga_released;
int ga_acquire(void) { ga_acquired++; return 3; }
void ga_release(int id) { assert(id == 3); ga_released++; }
int ga_live(void) { return 1; }
static int ga_disc_at = -1; // flag a discontinuity on this 1024-frame record
static _Atomic size_t ga_record; // written on the capture audio thread, reset by main
static _Atomic unsigned ga_stale_seen; // written on the capture audio thread, read by main (TSan, R0-3)
int ga_read2(int id, float *out, unsigned max, unsigned stale_ms, int *disc)
{
    assert(id == 3);
    ga_stale_seen = stale_ms;
    *disc = 0;
    if (!ga_go || pcm_pos >= pcm_frames)
        return 0;
    size_t n = pcm_frames - pcm_pos < 1024 ? pcm_frames - pcm_pos : 1024;
    assert(n * 8 <= max);
    for (size_t i = 0; i < n * 2; i++)
        out[i] = pcm16[pcm_pos * 2 + i] / 32768.0f;
    pcm_pos += n;
    *disc = (int)ga_record++ == ga_disc_at;
    return (int)(n * 8);
}
int ga_read(int id, float *out, unsigned max)
{
    int d;
    return ga_read2(id, out, max, 0, &d);
}

// ---- the sample and the sink -----------------------------------------------------------------------

static uint8_t *sample;
static size_t sizes[16], n_sizes, header_len; // sizes[0] is the header's, then each access unit
static size_t offsets[16];
static uint8_t is_key[16];

static pthread_mutex_t seen_mu = PTHREAD_MUTEX_INITIALIZER;
struct video_seen {
    size_t len;
    int key;
    uint8_t first[8];
    uint32_t checksum;
};
static struct video_seen videos[64];
static unsigned n_videos;
static uint8_t opus_frames[200][1300];
static size_t opus_len[200];
static unsigned n_opus;

static uint32_t checksum(const uint8_t *p, size_t n)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++)
        h = (h ^ p[i]) * 16777619u;
    return h;
}

static void sink_video(const uint8_t *au, size_t n, int key)
{
    pthread_mutex_lock(&seen_mu);
    assert(n_videos < 64);
    videos[n_videos++] = (struct video_seen){n, key, {0}, checksum(au, n)};
    memcpy(videos[n_videos - 1].first, au, n < 8 ? n : 8);
    pthread_mutex_unlock(&seen_mu);
}
static void sink_audio(const uint8_t *opus, size_t n)
{
    pthread_mutex_lock(&seen_mu);
    assert(n_opus < 200 && n <= 1300);
    memcpy(opus_frames[n_opus], opus, n);
    opus_len[n_opus++] = n;
    pthread_mutex_unlock(&seen_mu);
}
static const bc_sink sink = {.video = sink_video, .audio = sink_audio};

static unsigned count_videos(void)
{
    pthread_mutex_lock(&seen_mu);
    unsigned n = n_videos;
    pthread_mutex_unlock(&seen_mu);
    return n;
}
static unsigned count_opus(void)
{
    pthread_mutex_lock(&seen_mu);
    unsigned n = n_opus;
    pthread_mutex_unlock(&seen_mu);
    return n;
}

static int has_idr(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i + 3 < n; i++)
        if (!p[i] && !p[i + 1] && p[i + 2] == 1 && (p[i + 3] & 31) == 5)
            return 1;
    return 0;
}

static void load_sample(void)
{
    FILE *f = fopen("tests/data/capture-720p30.sizes", "r");
    assert(f);
    while (n_sizes < 16 && fscanf(f, "%zu", &sizes[n_sizes]) == 1)
        n_sizes++;
    fclose(f);
    header_len = sizes[0];
    f = fopen("tests/data/capture-720p30.h264", "rb");
    assert(f);
    size_t total = 0;
    for (size_t i = 0; i < n_sizes; i++)
        total += sizes[i];
    sample = malloc(total);
    assert(fread(sample, 1, total, f) == total);
    fclose(f);
    size_t at = 0;
    for (size_t i = 0; i < n_sizes; i++) {
        offsets[i] = at;
        at += sizes[i];
        is_key[i] = i > 0 && has_idr(sample + offsets[i], sizes[i]);
    }
    assert(is_key[1]); // the recording starts with its IDR
    f = fopen("tests/data/capture-720p30.pcm", "rb");
    assert(f);
    pcm16 = malloc(96000);
    assert(fread(pcm16, 1, 96000, f) == 96000);
    fclose(f);
    pcm_frames = 96000 / 4;
}

// ---- the fake helper -------------------------------------------------------------------------------

enum mode { H_NORMAL, H_BAD_TOKEN_FIRST, H_RECOVER, H_PAUSE_120HZ, H_DIES, H_ERROR, H_GARBAGE, H_NONE, H_WRONG_PROFILE, H_DEAF, H_FRAGMENTED, H_COALESCED, H_FLOOD, H_SLOW_HELLO,
            H_SILENT, H_PARTIAL, H_NO_IDR, H_NO_PROGRESS, H_RECOVER_HANG,
            H_EOF_HELLO, H_EOF_PROFILE, H_EOF_HEADERS, H_SHORT_COMMANDS, H_COMMAND_STALL, H_STOP_ERROR, H_STOP_OTHER_ERROR, H_RECOVER_ERROR, H_BUSY_FIRST, H_LAUNCH_DELAY, H_BAD_PROFILE_DIM, H_BAD_PROFILE_FPS,
            H_BAD_PROFILE_FLAGS, H_BAD_HEADERS_FLAGS, H_BAD_VIDEO_FLAGS, H_BAD_STATE_FLAGS, H_BAD_STATE, H_HEVC_ERROR, H_HEVC_BAD_KEY, H_HEVC_ZERO_TEMPORAL, H_HEVC_FORBIDDEN, H_HEVC_LAYER_HIGH, H_HEVC_LAYER_LOW };
static enum mode mode;
static uint32_t core_kernel = 0x10200000u, core_sdk;
static size_t core_sdk_size = sizeof(uint32_t);
static int core_sdk_rc, core_kernel_calls, core_sdk_calls;
uint32_t capture_kernel_firmware(void) { core_kernel_calls++; return core_kernel; }
int capture_sdk_firmware(uint32_t *sdk, size_t *size)
{
    assert(*size == sizeof *sdk);
    core_sdk_calls++;
    *sdk = core_sdk; *size = core_sdk_size;
    return core_sdk_rc;
}
static _Atomic int key_partly_sent, finish_key;
static unsigned command_writes;
static pthread_mutex_t stop_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t stop_cv = PTHREAD_COND_INITIALIZER;
static int gate_stop, stop_entered, release_stop;

// Bound both sides of the STOP gate with one deadline per wait.
static void wait_stop_flag(const int *flag)
{
    struct timespec deadline;
    assert(clock_gettime(CLOCK_REALTIME, &deadline) == 0);
    deadline.tv_sec += 5;
    while (!*flag)
        assert(pthread_cond_timedwait(&stop_cv, &stop_mu, &deadline) == 0);
}

// Linked only by the backend test object; this is the production session writer's send().
ssize_t capture_test_send(int fd, const void *buf, size_t n, int flags)
{
    if (n == CAP_HEADER_BYTES && ((const uint8_t *)buf)[0] == CAP_STOP) {
        pthread_mutex_lock(&stop_mu);
        if (gate_stop) {
            stop_entered = 1;
            pthread_cond_broadcast(&stop_cv);
            wait_stop_flag(&release_stop);
        }
        pthread_mutex_unlock(&stop_mu);
    }
    if (mode == H_COMMAND_STALL) { errno = EAGAIN; return -1; }
    if (mode == H_SHORT_COMMANDS) {
        unsigned attempt = command_writes++;
        if (attempt == 0 || attempt == 2) { errno = attempt == 0 ? EINTR : EAGAIN; return -1; }
        if (key_partly_sent && !finish_key) { errno = EAGAIN; return -1; }
        if (n == CAP_HEADER_BYTES && ((const uint8_t *)buf)[0] == CAP_KEYFRAME) key_partly_sent = 1;
        if (n > 3) n = 3;
    }
    return send(fd, buf, n, flags);
}
static char conn_path[200];
static _Atomic unsigned launches;
static struct {
    _Atomic int rejected, started, saw_eof, conn_mode_ok;
    uint32_t start[7];
    _Atomic unsigned keyframes, keyframes_after_live2, stops;
    uint32_t port;
    char hex[40];
} hs;

static int send_all(int fd, const void *p, size_t n)
{
    const uint8_t *bytes = p;
    while (n) {
        size_t take = mode == H_FRAGMENTED && n > 3 ? 3 : n;
        ssize_t w = send(fd, bytes, take, MSG_NOSIGNAL);
        if (w <= 0) return -1;
        bytes += w; n -= (size_t)w;
    }
    return 0;
}
static int send_msg(int fd, uint8_t type, uint8_t flags, const void *body, uint32_t len)
{
    uint8_t h[CAP_HEADER_BYTES];
    cap_pack_header(h, type, flags, len);
    return send_all(fd, h, sizeof h) || (len && send_all(fd, body, len)) ? -1 : 0;
}
static void send_state_flags(int fd, int state, uint8_t flags, const char *text)
{
    uint8_t m[100];
    size_t t = text ? strlen(text) : 0;
    m[0] = (uint8_t)state;
    memcpy(m + 1, text ? text : "", t);
    send_msg(fd, CAP_STATE, flags, m, (uint32_t)(1 + t));
}
static void send_state(int fd, int state, const char *text)
{
    send_state_flags(fd, state, 0, text);
}
static void send_profile(int fd, uint32_t w, uint32_t h, uint32_t fps)
{
    uint8_t p[16];
    cap_put32(p, w), cap_put32(p + 4, h), cap_put32(p + 8, fps), cap_put32(p + 12, 0x30);
    send_msg(fd, CAP_PROFILE, 0, p, 16);
}
static void send_au(int fd, unsigned i)
{
    if (hs.start[6]) {
        uint8_t au[] = {0, 0, 0, 1, (uint8_t)((19 + (i - 1) % 3) << 1), 1};
        if (mode == H_HEVC_BAD_KEY) au[4] = 2; // P slice falsely marked as key
        if (mode == H_HEVC_ZERO_TEMPORAL) au[5] = 0;
        if (mode == H_HEVC_FORBIDDEN) au[4] |= 0x80;
        if (mode == H_HEVC_LAYER_HIGH) au[4] |= 1;
        if (mode == H_HEVC_LAYER_LOW) au[5] |= 8;
        send_msg(fd, CAP_VIDEO, CAP_KEY, au, sizeof au);
    } else send_msg(fd, CAP_VIDEO, is_key[i] ? CAP_KEY : 0, sample + offsets[i], (uint32_t)sizes[i]);
}

static int connect_core(const uint8_t *token)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)hs.port)};
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) {
        close(fd);
        return -1;
    }
    uint8_t hello[4 + CAP_TOKEN_BYTES];
    cap_put32(hello, CAP_VERSION);
    memcpy(hello + 4, token, CAP_TOKEN_BYTES);
    send_msg(fd, CAP_HELLO, 0, hello, sizeof hello);
    return fd;
}

static uint64_t test_ms(void)
{
    struct timespec t;
    assert(!clock_gettime(CLOCK_MONOTONIC, &t));
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

static int read_until(int fd, uint8_t *p, size_t len, uint64_t deadline)
{
    while (len) {
        uint64_t now = test_ms();
        if (now >= deadline) return -1;
        struct pollfd pf = {.fd = fd, .events = POLLIN};
        int ready = poll(&pf, 1, (int)(deadline - now));
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0) return -1;
        ssize_t n = recv(fd, p, len, MSG_DONTWAIT);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n <= 0) return -1;
        p += n; len -= (size_t)n;
    }
    return 0;
}

// One deadline bounds the complete header and body, including fragmented commands.
static int poll_msg(int fd, int wait_ms, int *eof, uint8_t *body, size_t *len)
{
    uint64_t deadline = test_ms() + (unsigned)(wait_ms > 0 ? wait_ms : 1000);
    struct pollfd pf = {.fd = fd, .events = POLLIN};
    if (poll(&pf, 1, wait_ms) <= 0)
        return 0;
    uint8_t h[CAP_HEADER_BYTES];
    if (read_until(fd, h, sizeof h, deadline)) {
        *eof = 1;
        return 0;
    }
    cap_header hh;
    assert(!cap_parse_header(h, &hh) && hh.len <= 64);
    if (hh.len && read_until(fd, body, hh.len, deadline)) {
        *eof = 1;
        return 0;
    }
    if (hh.type == CAP_START) {
        assert(!(hh.flags & ~CAP_START_H265));
        __atomic_store_n(&hs.start[6], !!(hh.flags & CAP_START_H265), __ATOMIC_RELEASE);
    }
    *len = hh.len;
    return hh.type;
}

static void *helper_body(void *arg)
{
    (void)arg;
    char text[100] = {0};
    FILE *f = fopen(conn_path, "r");
    assert(f);
    assert(fread(text, 1, sizeof text - 1, f) > 0);
    fclose(f);
    unsigned port;
    char hex[40];
    assert(sscanf(text, "%u %32s", &port, hex) == 2 && strlen(hex) == 32);
    hs.port = port;
    strcpy(hs.hex, hex);
    uint8_t token[CAP_TOKEN_BYTES];
    for (int i = 0; i < CAP_TOKEN_BYTES; i++) {
        unsigned v;
        sscanf(hex + 2 * i, "%2x", &v);
        token[i] = (uint8_t)v;
    }
    if (mode == H_BAD_TOKEN_FIRST || mode == H_FLOOD) {
      for (unsigned attempt = 0; attempt < (mode == H_FLOOD ? 40u : 1u); attempt++) { // a stranger on loopback: refused, closed on, nothing served
        uint8_t wrong[CAP_TOKEN_BYTES];
        memcpy(wrong, token, sizeof wrong);
        wrong[CAP_TOKEN_BYTES - 1] ^= 1; // only the last byte differs
        int bad = connect_core(wrong);
        assert(bad >= 0);
        struct pollfd pf = {.fd = bad, .events = POLLIN};
        assert(poll(&pf, 1, 3000) > 0);
        uint8_t b;
        hs.rejected = recv(bad, &b, 1, 0) <= 0;
        close(bad);
      }
    }
    int slow[12];
    if (mode == H_SLOW_HELLO) for (unsigned i = 0; i < 12; i++) {
        slow[i] = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)hs.port)};
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        assert(!connect(slow[i], (struct sockaddr *)&a, sizeof a));
        assert(send(slow[i], "C", 1, MSG_NOSIGNAL) == 1);
    }
    int fd = connect_core(token);
    if (mode == H_SLOW_HELLO) for (unsigned i = 0; i < 12; i++) close(slow[i]);
    assert(fd >= 0);
    if (mode == H_EOF_HELLO) { close(fd); return NULL; }
    uint8_t body[64];
    size_t len = 0;
    int eof = 0, type;
    while (!eof && (type = poll_msg(fd, 3000, &eof, body, &len)) != CAP_START)
        assert(type == 0);
    if (eof && mode == H_COMMAND_STALL) { hs.saw_eof = 1; close(fd); return NULL; }
    assert(!eof && len == 24);
    for (int i = 0; i < 6; i++)
        hs.start[i] = cap_get32(body + 4 * i);
    hs.started = 1;
    if (mode == H_HEVC_ERROR) {
        assert(hs.start[6] == 1);
        send_state(fd, CAP_ERROR, CAP_HEVC_ERROR);
        close(fd); return NULL;
    }
    if (mode == H_SILENT || mode == H_PARTIAL) {
        if (mode == H_PARTIAL) {
            uint8_t partial[CAP_HEADER_BYTES + 3];
            cap_pack_header(partial, CAP_PROFILE, 0, 16);
            memset(partial + CAP_HEADER_BYTES, 0, 3);
            assert(!send_all(fd, partial, sizeof partial));
        }
        struct pollfd pf = {.fd = fd, .events = POLLIN};
        assert(poll(&pf, 1, 3000) > 0);
        uint8_t b;
        hs.saw_eof = recv(fd, &b, 1, 0) <= 0;
        close(fd); return NULL;
    }
    if (mode >= H_BAD_PROFILE_DIM && mode <= H_BAD_STATE) {
        uint8_t profile[16] = {0}, state = mode == H_BAD_STATE ? 0xff : CAP_LIVE;
        cap_put32(profile, mode == H_BAD_PROFILE_DIM ? UINT32_MAX : 1280);
        cap_put32(profile + 4, 720);
        cap_put32(profile + 8, mode == H_BAD_PROFILE_FPS ? UINT32_MAX : 30);
        if (mode <= H_BAD_PROFILE_FLAGS)
            send_msg(fd, CAP_PROFILE, mode == H_BAD_PROFILE_FLAGS ? CAP_KEY : 0, profile, sizeof profile);
        else if (mode == H_BAD_HEADERS_FLAGS)
            send_msg(fd, CAP_HEADERS, CAP_KEY, sample, (uint32_t)header_len);
        else if (mode == H_BAD_VIDEO_FLAGS) {
            send_msg(fd, CAP_PROFILE, 0, profile, sizeof profile);
            if (hs.start[6]) {
                static const uint8_t headers[] = {0,0,0,1,64,1,0,0,0,1,66,1,0,0,0,1,68,1};
                send_msg(fd, CAP_HEADERS, 0, headers, sizeof headers);
            } else send_msg(fd, CAP_HEADERS, 0, sample, (uint32_t)header_len);
            send_msg(fd, CAP_VIDEO, CAP_PAUSED, sample + offsets[1], (uint32_t)sizes[1]);
        } else send_msg(fd, CAP_STATE, mode == H_BAD_STATE_FLAGS ? CAP_PAUSED : 0, &state, 1);
        struct pollfd pf = {.fd = fd, .events = POLLIN};
        assert(poll(&pf, 1, 3000) > 0);
        uint8_t byte;
        hs.saw_eof = recv(fd, &byte, 1, 0) <= 0;
        close(fd); return NULL;
    }
    const int wrong = mode == H_WRONG_PROFILE;
    if (mode == H_COALESCED) {
        size_t total = 3 * CAP_HEADER_BYTES + 16 + header_len + 1;
        uint8_t *messages = calloc(1, total), *m = messages;
        assert(messages);
        cap_pack_header(m, CAP_PROFILE, 0, 16); m += CAP_HEADER_BYTES;
        cap_put32(m, hs.start[3]); cap_put32(m + 4, hs.start[4]); cap_put32(m + 8, hs.start[5]); m += 16;
        cap_pack_header(m, CAP_HEADERS, 0, (uint32_t)header_len); m += CAP_HEADER_BYTES;
        memcpy(m, sample, header_len); m += header_len;
        cap_pack_header(m, CAP_STATE, 0, 1); m[CAP_HEADER_BYTES] = CAP_LIVE;
        assert(!send_all(fd, messages, total)); free(messages);
    } else {
        send_state(fd, CAP_STARTING, "");
        if (mode == H_PAUSE_120HZ) {
            // Startup pause longer than first_media_ms (300 ms in this test) via CAP_PAUSED beats.
            for (int b = 0; b < 6; b++) {
                send_state_flags(fd, CAP_RECOVERING, CAP_PAUSED, "");
                usleep(100000);
            }
        }
        send_profile(fd, wrong ? 1920 : hs.start[3], wrong ? 1080 : hs.start[4], wrong ? 60 : hs.start[5]);
        if (mode == H_EOF_PROFILE) { close(fd); return NULL; }
        if (hs.start[6]) {
            static const uint8_t headers[] = {0,0,0,1,64,1,0,0,0,1,66,1,0,0,0,1,68,1};
            send_msg(fd, CAP_HEADERS, 0, headers, sizeof headers);
        } else send_msg(fd, CAP_HEADERS, 0, sample, (uint32_t)header_len);
        if (mode == H_EOF_HEADERS) { close(fd); return NULL; }
        send_state(fd, CAP_LIVE, "");
    }
    unsigned next = 1, resend = 0, lives = 1;
    int quiet_after = 0;
    for (;;) {
        // each core message first: a keyframe request is answered with the IDR again
        for (int k = 0; k < 4 && !eof; k++) {
            type = poll_msg(fd, 0, &eof, body, &len);
            if (!type)
                break;
            if (type == CAP_KEYFRAME) {
                hs.keyframes++;
                if (lives >= 2)
                    hs.keyframes_after_live2++;
                resend++;
            } else if (type == CAP_STOP) {
                hs.stops++;
                if (mode == H_DEAF)
                    continue; // never answers: the core must give up on it
                if (mode == H_STOP_ERROR) send_state(fd, CAP_ERROR, "Capture cleanup failed.");
                if (mode == H_STOP_OTHER_ERROR) send_state(fd, CAP_ERROR, "The encoder could not reopen.");
                usleep(200000); // cleanup takes a moment
                close(fd);
                return NULL;
            }
        }
        if (eof) {
            hs.saw_eof = 1;
            close(fd);
            return NULL;
        }
        if (mode == H_NO_IDR || (mode == H_NO_PROGRESS && next >= 4)) {
            usleep(1000); continue;
        }
        if (mode == H_RECOVER_ERROR && next >= 4) {
            send_state(fd, CAP_RECOVERING, "");
            send_state(fd, CAP_ERROR, "The encoder could not reopen.");
            usleep(20000); close(fd); return NULL;
        }
        if (mode == H_RECOVER_HANG && next >= 4) {
            send_state(fd, CAP_RECOVERING, "");
            usleep(20000); continue; // repeated state cannot extend the deadline
        }
        if (mode == H_DIES && next == 4) {
            close(fd);
            return NULL;
        }
        if (mode == H_ERROR && next == 4) {
            send_state(fd, CAP_ERROR, "The picture stopped.");
            usleep(50000);
            close(fd);
            return NULL;
        }
        if (mode == H_GARBAGE && next == 4) {
            send_msg(fd, 99, 0, NULL, 0);
            struct pollfd pf = {.fd = fd, .events = POLLIN};
            poll(&pf, 1, 3000);
            uint8_t b;
            hs.saw_eof = recv(fd, &b, 1, 0) <= 0;
            close(fd);
            return NULL;
        }
        if ((mode == H_RECOVER || mode == H_PAUSE_120HZ) && next == 6 && lives == 1) { // game switch: a gap, then a fresh session
            if (mode == H_PAUSE_120HZ) {
                // Mid-stream 120 Hz pause longer than recovery_ms (300 ms in this test).
                for (int b = 0; b < 6; b++) {
                    send_state_flags(fd, CAP_RECOVERING, CAP_PAUSED, "");
                    usleep(100000);
                }
            } else {
                send_state(fd, CAP_RECOVERING, "");
                usleep(150000);
            }
            send_profile(fd, hs.start[3], hs.start[4], hs.start[5]);
            if (hs.start[6]) {
                static const uint8_t headers[] = {0,0,0,1,64,1,0,0,0,1,66,1,0,0,0,1,68,1};
                send_msg(fd, CAP_HEADERS, 0, headers, sizeof headers);
            } else send_msg(fd, CAP_HEADERS, 0, sample, (uint32_t)header_len);
            send_state(fd, CAP_LIVE, "");
            lives = 2;
            send_au(fd, 1); // the first IDR again
            continue;
        }
        if (resend) {
            resend--;
            send_au(fd, 1);
        } else if (next < n_sizes) {
            send_au(fd, next++);
        } else {
            quiet_after = 1;
        }
        usleep(quiet_after ? 5000 : 2000);
    }
}

static _Atomic int helpers_alive;
static void *helper_thread(void *arg)
{
    void *r = helper_body(arg);
    helpers_alive--;
    return r;
}

static int launch_fails(void)
{
    launches++;
    return -2;
}

static int launch_io_fails(void) { launches++; return -1; }

static int launch(void)
{
    launches++;
    if (mode == H_NONE || (mode == H_BUSY_FIRST && launches == 1))
        return 0;
    struct stat st;
    assert(stat(conn_path, &st) == 0);
    hs.conn_mode_ok = (st.st_mode & 0777) == 0600;
    pthread_t t;
    helpers_alive++;
    assert(pthread_create(&t, NULL, helper_thread, NULL) == 0);
    pthread_detach(t);
    if (mode == H_LAUNCH_DELAY) usleep(700000);
    return 0;
}

// ---- the test ---------------------------------------------------------------------------------------

#define WAIT(cond, ms)                                                   \
    do {                                                                 \
        int w_ = 0;                                                      \
        while (!(cond) && w_++ < (ms) / 5)                               \
            usleep(5000);                                                \
        if (!(cond)) {                                                   \
            fprintf(stderr, "timeout waiting for: %s (state %s, error '%s')\n", #cond, bc_state(), bc_error()); \
            assert(cond);                                                \
        }                                                                \
    } while (0)

static void reset(enum mode m)
{
    for (int i = 0; helpers_alive > 0 && i < 1000; i++) // the last scenario's helper has left
        usleep(5000);
    assert(helpers_alive == 0);
    mode = m;
    memset(&hs, 0, sizeof hs);
    launches = 0;
    key_partly_sent = finish_key = 0; command_writes = 0;
    pthread_mutex_lock(&seen_mu);
    n_videos = n_opus = 0;
    pthread_mutex_unlock(&seen_mu);
    pcm_pos = 0;
    ga_record = 0;
    ga_go = 0;
    ga_acquired = ga_released = 0;
    stops_of_stream = alerts = 0;
    alert_text[0] = 0;
    call_on = 1;
}

static int port_open(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)hs.port)};
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int r = connect(fd, (struct sockaddr *)&a, sizeof a) == 0;
    close(fd);
    return r;
}

static void check_stopped_clean(void)
{
    WAIT(!strcmp(bc_state(), "off") || !strcmp(bc_state(), "error"), 6000);
    WAIT(ga_released == ga_acquired, 1000);
    assert(access(conn_path, F_OK) != 0); // the token file is gone
    assert(hs.port == 0 || !port_open()); // and nothing listens
    assert(bc_holds_controller() == 0 && !strcmp(bc_controller(), "ok"));
}

static void expect_start(unsigned selector, unsigned flag, unsigned bitrate, unsigned w, unsigned h, unsigned fps)
{
    assert(hs.start[0] == selector && hs.start[1] == flag && hs.start[2] == bitrate);
    assert(hs.start[3] == w && hs.start[4] == h && hs.start[5] == fps);
}

// One normal Go Live of a profile: the picture and sound as recorded, the keyframe round trip.
static void normal_run(int quality, unsigned selector, unsigned flag, unsigned bitrate, unsigned w, unsigned h, unsigned fps)
{
    reset(H_NORMAL);
    pref_quality = quality;
    assert(bc_start() == 0);
    assert(!strcmp(bc_state(), "starting") || !strcmp(bc_state(), "live"));
    WAIT(!strcmp(bc_state(), "live"), 5000);
    assert(launches == 1 && hs.conn_mode_ok && hs.started);
    expect_start(selector, flag, bitrate, w, h, fps);
    assert(!__atomic_load_n(&hs.start[6], __ATOMIC_ACQUIRE)); // AVC keeps original 24-byte START with zero flags.
    int pw, ph, pfps;
    bc_profile(&pw, &ph, &pfps);
    assert((unsigned)pw == w && (unsigned)ph == h && (unsigned)pfps == fps);
    ga_go = 1;
    WAIT(count_videos() >= 13 && count_opus() >= (ga_disc_at < 0 ? 50u : 49u), 5000);
    usleep(150000);
    pthread_mutex_lock(&seen_mu);
    // The headers first as an access unit of their own (stream.c keeps them for the IDRs), then
    // every access unit as recorded: boundaries, sizes, bytes and keyframe flags.
    assert(n_videos == 13);
    assert(videos[0].len == header_len && !videos[0].key && videos[0].checksum == checksum(sample, header_len));
    for (unsigned i = 1; i < n_sizes; i++) {
        assert(videos[i].len == sizes[i]);
        assert(videos[i].key == is_key[i]);
        assert(videos[i].checksum == checksum(sample + offsets[i], sizes[i]));
        assert(!memcmp(videos[i].first, "\0\0\0\1", 4));
    }
    // Sound: half a second is exactly 50 frames of 10 ms, each a stereo Opus frame.
    // 24000 frames are exactly 50 frames of 10 ms; a flagged cut drops the half frame waiting
    // (10 records of 1024 = 10240 frames: 21 whole frames, 160 left over, thrown away) so the rest
    // starts a clean frame: 13760 frames more = 28 whole, never 50 spliced across the cut.
    assert(n_opus == (ga_disc_at < 0 ? 50u : 49u));
    assert(ga_stale_seen == 100);
    int err;
    OpusDecoder *dec = opus_decoder_create(48000, 2, &err);
    double energy = 0;
    for (unsigned i = 0; i < n_opus; i++) {
        assert(opus_packet_get_nb_channels(opus_frames[i]) == 2);
        assert(opus_packet_get_samples_per_frame(opus_frames[i], 48000) == 480);
        int16_t out[960];
        assert(opus_decode(dec, opus_frames[i], (opus_int32)opus_len[i], out, 480, 0) == 480);
        for (int s = 0; s < 960; s++)
            energy += (double)out[s] * out[s];
    }
    opus_decoder_destroy(dec);
    assert(energy > 1e9); // not silence
    pthread_mutex_unlock(&seen_mu);

    // A viewer lost the picture: the helper is asked, answers with an IDR; a burst is one request.
    const unsigned before = count_videos();
    bc_request_keyframe();
    bc_request_keyframe();
    WAIT(count_videos() > before, 2000);
    usleep(300000);
    assert(hs.keyframes == 1 && count_videos() == before + 1);
    pthread_mutex_lock(&seen_mu);
    assert(videos[before].key && videos[before].checksum == checksum(sample + offsets[1], sizes[1]));
    pthread_mutex_unlock(&seen_mu);
    usleep(250000);
    bc_request_keyframe(); // after the spacing: a new request goes through
    WAIT(hs.keyframes == 2, 2000);

    bc_stop();
    check_stopped_clean();
    assert(!strcmp(bc_state(), "off") && !bc_error()[0] && hs.stops == 1);
    assert(stops_of_stream == 0 && alerts == 0);
    bc_profile(&pw, &ph, &pfps); // the requested one again
    assert(pw == (h >= 1080 ? 1920 : 1280));
}

struct racer {
    int result;
};
static void *racer_thread(void *arg)
{
    ((struct racer *)arg)->result = bc_start();
    return NULL;
}

static void firmware_cases(void)
{
    const uint32_t fw[] = {0x13000000u, 0x13000009u, 0x1300ffffu,
                           0x10200000u, 0x13600000u, 0x14000000u, 0};
    unsigned before = launches;
    for (unsigned i = 0; i < sizeof fw / sizeof *fw; i++) {
        core_kernel = fw[i]; core_sdk = 0;
        pref_method = 0;
        core_kernel_calls = core_sdk_calls = 0;
        pref_h265 = 0;
        assert(!bc_video_h265() && !core_kernel_calls && !core_sdk_calls);
        pref_h265 = 1;
        int expected = i < 3;
        assert(cap_hardware_h265(fw[i]) == expected);
        assert(bc_video_h265() == expected);
        assert(core_kernel_calls == 1 && core_sdk_calls == !fw[i]);
        pref_method = 1; fake_dummy_uid = -1;
        assert(!bc_needs_pairing() && bc_video_h265() == expected);
        fake_dummy_uid = rp_paired = 0x200;
        core_kernel_calls = core_sdk_calls = 0;
        assert(bc_needs_pairing() && bc_video_h265());
        assert(!core_kernel_calls && !core_sdk_calls); // Remote Play ignores core firmware.
        pref_h265 = 0;
        assert(!bc_video_h265());
        fake_dummy_uid = rp_paired = -1;
    }
    // Remote Play has its own switch; the one shown for the chosen method decides, fallback too.
    core_kernel = 0x13000009u; core_sdk = 0;
    pref_method = 1; fake_dummy_uid = rp_paired = 0x200;
    pref_h265 = 1; pref_rp_hevc = 0;
    assert(bc_needs_pairing() && !bc_video_h265());
    pref_h265 = 0; pref_rp_hevc = 1;
    assert(bc_video_h265());
    fake_dummy_uid = rp_paired = -1; // no paired dummy: falls back to the encoder
    assert(!bc_needs_pairing() && bc_video_h265());
    pref_h265 = 1; pref_rp_hevc = 0;
    assert(!bc_video_h265());
    pref_method = 0;
    assert(bc_video_h265());
    pref_h265 = 0; pref_rp_hevc = 1;
    assert(!bc_video_h265());
    pref_rp_hevc = -1;
    core_kernel = 0; core_sdk = 0x13000009u;
    pref_method = 0; pref_h265 = 1;
    assert(capture_firmware() == core_sdk && bc_video_h265());
    core_sdk_rc = -1;
    assert(!capture_firmware() && !bc_video_h265());
    core_sdk_rc = 0; core_sdk_size = 3;
    assert(!capture_firmware() && !bc_video_h265());
    core_sdk_size = 8;
    assert(!capture_firmware() && !bc_video_h265());
    core_kernel = 0x10200009u;
    assert(capture_firmware() == core_kernel && !bc_video_h265()); // Kernel wins.
    core_sdk_size = sizeof(uint32_t); core_sdk = 0;
    assert(launches == before && !helpers_alive && access(conn_path, F_OK) != 0);
    pref_h265 = 0;
}

static void deadline_cases(void)
{
    for (int payload = 0; payload < 2; payload++) {
        int pair[2]; assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
        uint8_t message[CAP_HEADER_BYTES + 4] = {0}, body[64];
        cap_pack_header(message, CAP_START, 0, 4);
        size_t partial = payload ? CAP_HEADER_BYTES + 2 : 3;
        assert(send(pair[1], message, partial, 0) == (ssize_t)partial);
        uint64_t start = test_ms();
        int eof = 0; size_t len = 0;
        assert(!poll_msg(pair[0], 30, &eof, body, &len) && eof);
        assert(test_ms() - start >= 30 && test_ms() - start < 1000);
        close(pair[0]); close(pair[1]);
    }
}

static void gap_cases(void)
{
    static const struct { long long gap, period; int bucket; } cases[] = {
        {49, 100, 0}, {50, 100, 1}, {89, 100, 1}, {90, 100, 2},
        {110, 100, 2}, {111, 100, 3}, {150, 100, 3}, {151, 100, 4},
        {250, 100, 4}, {251, 100, 5},
        {1, 3, 0}, {2, 3, 1}, {3, 3, 2}, {4, 3, 3}, {5, 3, 4}, {7, 3, 4}, {8, 3, 5},
        {16666, 33333, 0}, {16667, 33333, 1}, {29999, 33333, 1}, {30000, 33333, 2},
        {36666, 33333, 2}, {36667, 33333, 3}, {49999, 33333, 3}, {50000, 33333, 4},
        {83332, 33333, 4}, {83333, 33333, 5},
        {LLONG_MAX, LLONG_MAX, 2}, {LLONG_MAX, 1, 5},
        {LLONG_MAX / 2, LLONG_MAX, 0}, {LLONG_MAX / 2 + 1, LLONG_MAX, 1},
        {1, 0, 0}, {-1, 1, 0}
    };
    for (unsigned i = 0; i < sizeof cases / sizeof *cases; i++)
        assert(cap_gap_bucket(cases[i].gap, cases[i].period) == cases[i].bucket);
}

int main(void)
{
    char dir[] = "/tmp/capture-backend-XXXXXX";
    deadline_cases();
    gap_cases();
    load_sample();
    assert(mkdtemp(dir));
    snprintf(conn_path, sizeof conn_path, "%s/capture.conn", dir);
    capture_set_conn_file(conn_path);
    capture_set_launcher(launch);
    capture_set_timeouts(3000, 2500);
    bc_set_sink(&sink);
    int cases = 0;
    firmware_cases();
    for (enum mode invalid = H_BAD_PROFILE_DIM; invalid <= H_BAD_STATE; invalid++) {
        reset(invalid);
        assert(bc_start() == 0);
        WAIT(!strcmp(bc_state(), "error"), 6000);
        check_stopped_clean();
        assert(count_videos() == (invalid == H_BAD_VIDEO_FLAGS ? 1u : 0u));
        cases++;
    }

    // Every profile reaches the encoder at the non-Nitro Auto limit of 4 Mbit/s.
    // Each run delivers the recording exactly. Only 720p30
    // and 1080p60 are console-tested; 720p60 and 1080p30 pass through.
    normal_run(0, 3, 0, 4000000, 1280, 720, 30), cases++;
    normal_run(1, 3, 1, 4000000, 1280, 720, 60), cases++;
    normal_run(2, 4, 0, 4000000, 1920, 1080, 30), cases++;
    normal_run(3, 4, 1, 4000000, 1920, 1080, 60), cases++;
    // Getter results: missing/reset (-1), none, Classic, Nitro, Basic, unknown.
    const int premiums[] = {-1, 0, 1, 2, 3, 99};
    const unsigned nitro_mbps[] = {6, 8, 9, 9};
    const int manual_levels[] = {2, 19, 25};
    for (unsigned p = 0; p < sizeof premiums / sizeof *premiums; p++) {
        premium_type = premiums[p];
        for (int q = 0; q < 4; q++) {
            unsigned w = q < 2 ? 1280 : 1920, h = q < 2 ? 720 : 1080;
            unsigned fps = q % 2 ? 60 : 30, selector = q < 2 ? 3 : 4;
            unsigned mbps = premium_type == 1 || premium_type == 2 ? nitro_mbps[q] : 4;
            pref_bitrate = 0;
            normal_run(q, selector, q % 2, mbps * 1000000, w, h, fps), cases++;
            // Manual mapping and caps stay independent of Nitro, for every quality.
            for (unsigned m = 0; m < sizeof manual_levels / sizeof *manual_levels; m++) {
                pref_bitrate = manual_levels[m];
                unsigned cap = q < 2 ? 10 : 20;
                mbps = (unsigned)pref_bitrate + 1;
                normal_run(q, selector, q % 2, (mbps < cap ? mbps : cap) * 1000000,
                           w, h, fps), cases++;
            }
        }
    }
    premium_type = -1;
    // A custom bitrate (prefs level n: n + 1 Mbit/s), held to what the stream announces to
    // Discord: 10 Mbit/s at 720p, 20 at 1080p.
    pref_bitrate = 2;
    normal_run(0, 3, 0, 3000000, 1280, 720, 30), cases++;
    pref_bitrate = 19;
    normal_run(0, 3, 0, 10000000, 1280, 720, 30), cases++;
    normal_run(3, 4, 1, 20000000, 1920, 1080, 60), cases++;
    pref_bitrate = 0;
    pref_quality = 0;

    // The owner reports a cut in the sound (records dropped, a stale backlog, a reopened capture):
    // the Opus framing starts clean there.
    ga_disc_at = 10;
    normal_run(0, 3, 0, 4000000, 1280, 720, 30), cases++;
    ga_disc_at = -1;

    // Repeated and concurrent starts are one Go Live: one helper launch, one connection.
    reset(H_NORMAL);
    {
        pthread_t t[4];
        struct racer r[4] = {{-9}, {-9}, {-9}, {-9}};
        for (int i = 0; i < 4; i++)
            pthread_create(&t[i], NULL, racer_thread, &r[i]);
        for (int i = 0; i < 4; i++) {
            pthread_join(t[i], NULL);
            assert(r[i].result == 0);
        }
        assert(bc_start() == 0 && bc_start() == 0);
        WAIT(!strcmp(bc_state(), "live"), 5000);
        usleep(300000);
        assert(launches == 1);
        bc_stop();
        bc_stop(); // twice is harmless
        check_stopped_clean();
        assert(!strcmp(bc_state(), "off") && hs.stops == 1);
        cases++;
    }

    // A stranger who connects first, with a token one byte off, is refused and closed on; the real
    // helper then goes live.
    reset(H_BAD_TOKEN_FIRST);
    assert(bc_start() == 0);
    WAIT(!strcmp(bc_state(), "live"), 8000);
    assert(hs.rejected && hs.started);
    bc_stop();
    check_stopped_clean();
    cases++;

    // Wire fragmentation/coalescing and more than 32 wrong tokens cannot abort startup.
    const enum mode good_wire[] = {H_FRAGMENTED, H_COALESCED, H_FLOOD, H_SLOW_HELLO};
    for (unsigned i = 0; i < sizeof good_wire / sizeof *good_wire; i++) {
        reset(good_wire[i]);
        assert(!bc_start());
        WAIT(!strcmp(bc_state(), "live"), 5000);
        WAIT(count_videos() >= 13, 5000);
        assert(launches == 1);
        bc_stop(); check_stopped_clean();
        assert(!strcmp(bc_state(), "off") && hs.stops == 1);
        cases++;
    }
    const enum mode failed_wire[] = {H_SILENT, H_PARTIAL, H_NO_IDR, H_NO_PROGRESS, H_RECOVER_HANG,
                                     H_EOF_HELLO, H_EOF_PROFILE, H_EOF_HEADERS};
    capture_set_media_timeouts(500, 500, 500);
    for (unsigned i = 0; i < sizeof failed_wire / sizeof *failed_wire; i++) {
        reset(failed_wire[i]);
        assert(!bc_start());
        WAIT(!strcmp(bc_state(), "error"), 2500);
        check_stopped_clean();
        if (i < 5) assert(strstr(bc_error(), "stopped responding"));
        cases++;
    }
    capture_set_media_timeouts(CAP_FIRST_MEDIA_MS, CAP_MEDIA_MS, CAP_RECOVERY_MS);

    // Short START, then a partially written keyframe while STOP waits. No header is spliced.
    reset(H_SHORT_COMMANDS);
    assert(!bc_start());
    WAIT(!strcmp(bc_state(), "live"), 5000);
    bc_request_keyframe();
    WAIT(key_partly_sent, 1000);
    bc_stop(); finish_key = 1;
    check_stopped_clean();
    assert(!strcmp(bc_state(), "off") && hs.keyframes == 1 && hs.stops == 1);
    cases++;
    // A command that never makes progress ends the session independently of media deadlines.
    reset(H_COMMAND_STALL);
    assert(!bc_start());
    WAIT(!strcmp(bc_state(), "error"), 2500);
    check_stopped_clean();
    assert(strstr(bc_error(), "receive a command"));
    cases++;

    reset(H_STOP_ERROR);
    assert(!bc_start()); WAIT(!strcmp(bc_state(), "live"), 5000);
    bc_stop(); check_stopped_clean();
    assert(!strcmp(bc_state(), "error") && strstr(bc_error(), "cleanup failed")); cases++;

    // Console user changes explain both clean stops and invalidated capture cleanup.
    // Other errors still survive the stop, and the next run forgets the stop reason.
    const enum mode user_stop_modes[] = {H_NORMAL, H_STOP_ERROR, H_STOP_OTHER_ERROR};
    for (unsigned i = 0; i < sizeof user_stop_modes / sizeof *user_stop_modes; i++) {
        reset(user_stop_modes[i]);
        assert(!bc_start()); WAIT(!strcmp(bc_state(), "live"), 5000);
        bc_stop_user_changed(); bc_stop(); // stream_golive(0) also issues a normal stop
        check_stopped_clean(); WAIT(alerts == 1, 1000);
        const char *expected = user_stop_modes[i] == H_STOP_OTHER_ERROR ?
            "The encoder could not reopen." : "The console user changed.";
        assert(!strcmp(bc_state(), "error") && !strcmp(bc_error(), expected));
        char expected_alert[160];
        snprintf(expected_alert, sizeof expected_alert, "Go Live stopped: %s", expected);
        assert(!strcmp(alert_text, expected_alert));
        cases++;
    }
    reset(H_STOP_ERROR);
    assert(!bc_start()); WAIT(!strcmp(bc_state(), "live"), 5000);
    bc_stop(); check_stopped_clean();
    assert(!strcmp(bc_error(), "Capture cleanup failed.")); cases++;

    // The PS5 tore capture down before the user poll saw the switch: the later user change
    // names the cause; a call joined or left then clears the old error.
    bc_stop_user_changed();
    assert(!strcmp(bc_state(), "error") && !strcmp(bc_error(), "The console user changed."));
    bc_forget_error();
    assert(!strcmp(bc_state(), "off") && !strcmp(bc_error(), ""));
    bc_forget_error(); // idempotent when nothing is wrong
    assert(!strcmp(bc_state(), "off"));
    cases++;

    reset(H_RECOVER_ERROR);
    assert(!bc_start()); WAIT(!strcmp(bc_state(), "error"), 5000);
    assert(!strcmp(bc_error(), "The encoder could not reopen.")); check_stopped_clean(); cases++;

    reset(H_LAUNCH_DELAY);
    assert(!bc_start()); WAIT(!strcmp(bc_state(), "live"), 5000);
    bc_stop(); check_stopped_clean(); cases++;

    // A prior helper still owns the lock: a later scheduled launch succeeds.
    reset(H_BUSY_FIRST); capture_set_timeouts(12000, 2500);
    assert(!bc_start()); WAIT(!strcmp(bc_state(), "live"), 11000);
    assert(launches == 2); bc_stop(); check_stopped_clean(); cases++;
    capture_set_timeouts(3000, 2500);

    // A game or display switch: the helper reports recovering, a gap, then a fresh session with its
    // own SPS/PPS and an IDR. The core stays "live" (the Discord stream holds) through it and asks
    // for a keyframe once the picture is back.
    reset(H_RECOVER);
    assert(bc_start() == 0);
    WAIT(!strcmp(bc_state(), "live"), 5000);
    {
        unsigned samples = 0;
        while (count_videos() < 12 + 1 + 1 + 2 && samples++ < 600) { // headers, 5 AUs, headers again, IDR...
            const char *s = bc_state();
            assert(!strcmp(s, "live")); // never "error" or "starting" in the gap
            usleep(5000);
        }
        WAIT(hs.keyframes_after_live2 >= 1, 3000);
        pthread_mutex_lock(&seen_mu);
        unsigned headers = 0, after_second_headers_key = 0, seen_headers = 0;
        for (unsigned i = 0; i < n_videos; i++) {
            if (videos[i].len == header_len && !videos[i].key) {
                headers++;
                seen_headers++;
            } else if (seen_headers == 2 && videos[i].key) {
                after_second_headers_key++;
            }
        }
        assert(headers == 2 && after_second_headers_key >= 1);
        pthread_mutex_unlock(&seen_mu);
        assert(!strcmp(bc_state(), "live"));
    }
    bc_stop();
    check_stopped_clean();
    assert(!strcmp(bc_state(), "off") && stops_of_stream == 0);
    cases++;

    // R15-2: intentional 120 Hz pause (CAP_RECOVERING + CAP_PAUSED heartbeats) survives both
    // startup and mid-stream pauses exceeding first_media_ms and recovery_ms, then resumes.
    reset(H_PAUSE_120HZ);
    capture_set_media_timeouts(300, 300, 300);
    assert(bc_start() == 0);
    WAIT(!strcmp(bc_state(), "live"), 5000);
    WAIT(hs.keyframes_after_live2 >= 1, 5000);
    assert(!strcmp(bc_state(), "live"));
    bc_stop();
    check_stopped_clean();
    assert(!strcmp(bc_state(), "off") && stops_of_stream == 0);
    capture_set_media_timeouts(CAP_FIRST_MEDIA_MS, CAP_MEDIA_MS, CAP_RECOVERY_MS);
    cases++;

    // The helper dies mid-stream: an error, the Discord stream is taken down, the game is told;
    // and Go Live can be started again afterwards.
    reset(H_DIES);
    assert(bc_start() == 0);
    WAIT(!strcmp(bc_state(), "error"), 6000);
    assert(!strcmp(bc_error(), "Capture stopped."));
    WAIT(stops_of_stream == 1 && alerts == 1, 2000);
    assert(strstr(alert_text, "Go Live stopped"));
    check_stopped_clean();
    normal_run(0, 3, 0, 4000000, 1280, 720, 30);
    cases++;

    // The helper says why before it goes: that text is the error.
    reset(H_ERROR);
    assert(bc_start() == 0);
    WAIT(!strcmp(bc_state(), "error"), 6000);
    assert(!strcmp(bc_error(), "The picture stopped."));
    // R1-4: a saved error snapshot survives a writer clearing shared status.
    {
        const char *saved_error = bc_error();
        bc_forget_error();
        assert(!strcmp(saved_error, "The picture stopped."));
        assert(!strcmp(bc_error(), ""));
    }
    check_stopped_clean();
    cases++;

    // A message the helper never sends: the connection is closed on it.
    reset(H_GARBAGE);
    assert(bc_start() == 0);
    WAIT(!strcmp(bc_state(), "error"), 6000);
    WAIT(hs.saw_eof, 3000);
    check_stopped_clean();
    cases++;

    // No helper at all (elfldr did not run it): an error after the timeout, nothing left behind.
    reset(H_NONE);
    capture_set_timeouts(700, 2500);
    assert(bc_start() == 0);
    WAIT(!strcmp(bc_state(), "error"), 6000);
    assert(!strcmp(bc_error(), "Capture did not start.") && launches == 1);
    check_stopped_clean();
    capture_set_timeouts(3000, 2500);
    cases++;

    // The helper is not in the app's assets (the launcher fails every time): an error that says so.
    reset(H_NONE);
    capture_set_timeouts(700, 2500);
    capture_set_launcher(launch_fails);
    assert(bc_start() == 0);
    WAIT(!strcmp(bc_state(), "error"), 6000);
    assert(!strcmp(bc_error(), "The capture helper is missing."));
    check_stopped_clean();
    capture_set_launcher(launch);
    capture_set_timeouts(3000, 2500);
    cases++;

    reset(H_NONE); capture_set_timeouts(700, 2500); capture_set_launcher(launch_io_fails);
    assert(!bc_start()); WAIT(!strcmp(bc_state(), "error"), 3000);
    assert(!strcmp(bc_error(), "The capture helper could not be loaded.")); check_stopped_clean(); cases++;
    capture_set_launcher(launch); capture_set_timeouts(3000, 2500);

    // The call ends while live: Go Live ends with it, as asked, no error.
    reset(H_NORMAL);
    assert(bc_start() == 0);
    WAIT(!strcmp(bc_state(), "live"), 5000);
    call_on = 0;
    WAIT(!strcmp(bc_state(), "off"), 6000);
    assert(hs.stops == 1 && !bc_error()[0] && alerts == 0);
    check_stopped_clean();
    cases++;

    // The profile the encoder reports is the one bc_profile gives while live.
    reset(H_WRONG_PROFILE);
    pref_quality = 0;
    assert(bc_start() == 0);
    WAIT(!strcmp(bc_state(), "live"), 5000);
    {
        int w, h, fps;
        WAIT((bc_profile(&w, &h, &fps), w == 1920), 2000);
        assert(h == 1080 && fps == 60);
    }
    bc_stop();
    check_stopped_clean();
    {
        int w, h, fps;
        bc_profile(&w, &h, &fps);
        assert(w == 1280 && h == 720 && fps == 30);
    }
    cases++;

    // R7-3: a helper that ignores the stop times out with the existing helper-stall error
    // instead of silent cancellation, and the core closes on it without hanging.
    reset(H_DEAF);
    assert(bc_start() == 0);
    WAIT(!strcmp(bc_state(), "live"), 5000);
    bc_stop();
    WAIT(hs.stops == 1, 2000);
    WAIT(!strcmp(bc_state(), "error"), 6000);
    assert(!strcmp(bc_error(), "The capture helper stopped responding."));
    WAIT(hs.saw_eof && stops_of_stream == 1 && alerts == 1, 2000);
    assert(!strcmp(alert_text, "Go Live stopped: The capture helper stopped responding."));
    check_stopped_clean();
    cases++;

    // R7-3/R7-7: hold the worker at its committed STOP, before it can time out.
    // A restart must be rejected, never accepted then cancelled by that timeout.
    reset(H_DEAF);
    pthread_mutex_lock(&stop_mu);
    gate_stop = 1; stop_entered = release_stop = 0;
    pthread_mutex_unlock(&stop_mu);
    assert(bc_start() == 0);
    WAIT(!strcmp(bc_state(), "live"), 5000);
    bc_stop();
    pthread_mutex_lock(&stop_mu);
    wait_stop_flag(&stop_entered);
    assert(bc_start() == -1);
    assert(!strcmp(bc_error(), "Go Live is stopping, try again."));
    assert(launches == 1 && stops_of_stream == 0 && alerts == 0);
    release_stop = 1;
    pthread_cond_broadcast(&stop_cv);
    pthread_mutex_unlock(&stop_mu);
    WAIT(hs.saw_eof && stops_of_stream == 1 && alerts == 1, 6000);
    assert(!strcmp(bc_state(), "error"));
    assert(!strcmp(bc_error(), "The capture helper stopped responding."));
    check_stopped_clean();
    pthread_mutex_lock(&stop_mu);
    gate_stop = 0;
    pthread_mutex_unlock(&stop_mu);
    // Once old teardown finishes, a fresh start works and has no inherited failure.
    reset(H_NORMAL);
    WAIT(bc_start() == 0, 2000);
    WAIT(!strcmp(bc_state(), "live"), 5000);
    assert(launches == 1 && stops_of_stream == 0 && alerts == 0);
    bc_stop();
    check_stopped_clean();
    assert(!strcmp(bc_state(), "off") && !bc_error()[0]);
    cases++;

    // Preference-off stays byte identical on FW13; preference-on snapshots HEVC directly.
    core_kernel = 0x13000009u;
    pref_h265 = 0; pref_method = 0;
    normal_run(0, 3, 0, 4000000, 1280, 720, 30);
    assert(!bc_video_h265());
    pref_h265 = 1;
    assert(bc_video_h265());
    pref_method = 1; fake_dummy_uid = -1;
    assert(!bc_needs_pairing() && bc_video_h265()); // fallback chooses actual hardware HEVC
    pref_method = 0;
    reset(H_NORMAL);
    assert(!bc_start());
    WAIT(!strcmp(bc_state(), "live"), 5000);
    WAIT(count_videos() >= 4, 3000);
    assert(__atomic_load_n(&hs.start[6], __ATOMIC_ACQUIRE) == 1 && bc_video_h265());
    pthread_mutex_lock(&seen_mu);
    for (unsigned i = 1; i < n_videos; i++) {
        assert(videos[i].key && videos[i].len == 6);
        unsigned t = videos[i].first[4] >> 1;
        assert(t == 19 || t == 20 || t == 21);
    }
    pthread_mutex_unlock(&seen_mu);
    bc_stop(); check_stopped_clean(); cases++;
    reset(H_HEVC_ERROR);
    assert(!bc_start());
    WAIT(!strcmp(bc_state(), "error"), 5000);
    check_stopped_clean();
    assert(!strcmp(bc_error(), CAP_HEVC_ERROR) && launches == 1 && hs.start[6] == 1);
    cases++;
    for (enum mode malformed = H_HEVC_BAD_KEY; malformed <= H_HEVC_LAYER_LOW; malformed++) {
        reset(malformed);
        assert(!bc_start());
        WAIT(!strcmp(bc_state(), "error"), 5000);
        check_stopped_clean();
        assert(count_videos() == 1); // only headers, never false-key picture
        cases++;
    }
    core_kernel = 0x10200000u; pref_h265 = 0;
    normal_run(0, 3, 0, 4000000, 1280, 720, 30);

    pref_h265 = 1; // Unsupported core firmware keeps wireless capture/fallback on AVC.
    // Phase-1 backend choice: hardware encoder is default; Remote Play is allowed only when a
    // paired managed dummy user is selected, without requiring USB or claiming the controller.
    pref_method = 0;
    fake_dummy_uid = -1;
    for (int setup = 0; setup < 3; setup++) {
        usb_on = setup != 0;
        rp_paired = setup == 2 ? 5 : -1;
        usb_probes = 0;
        bc_set_usb_probe(usb_probe);
        assert(!bc_needs_pairing() && !bc_video_h265() && !strcmp(bc_controller(), "ok"));
        reset(H_NORMAL);
        assert(bc_start() == 0);
        WAIT(!strcmp(bc_state(), "live"), 5000);
        assert(launches == 1 && bc_holds_controller() == 0);
        bc_stop();
        check_stopped_clean();
        assert(usb_probes == 0); // even a paired USB pad is never probed for the encoder
    }

    // Remote Play requested without any dummy user (unpaired or only a normal user paired):
    // falls back to hardware encoder with a clear log line.
    pref_method = 1;
    fake_dummy_uid = -1;
    for (int paired_uid = -1; paired_uid <= 5; paired_uid += 6) {
        rp_paired = paired_uid;
        usb_on = 0;
        usb_probes = 0;
        fallback_logs = 0;
        bc_set_usb_probe(usb_probe);
        assert(!bc_needs_pairing() && !bc_video_h265() && !strcmp(bc_controller(), "ok"));
        reset(H_NORMAL);
        assert(bc_start() == 0);
        WAIT(!strcmp(bc_state(), "live"), 5000);
        assert(launches == 1 && usb_probes == 0 && !bc_holds_controller() && fallback_logs >= 1);
        bc_stop();
        check_stopped_clean();
    }

    // Remote Play requested with a dummy user that exists but is not the paired capture target:
    // still falls back to hardware encoder.
    fake_dummy_uid = 0x200;
    rp_paired = 5;
    usb_on = 0;
    usb_probes = 0;
    fallback_logs = 0;
    bc_set_usb_probe(usb_probe);
    assert(!bc_needs_pairing() && !bc_video_h265() && !strcmp(bc_controller(), "ok"));
    reset(H_NORMAL);
    assert(bc_start() == 0);
    WAIT(!strcmp(bc_state(), "live"), 5000);
    assert(launches == 1 && usb_probes == 0 && !bc_holds_controller() && fallback_logs >= 1);
    bc_stop();
    check_stopped_clean();

    // No automatic fallback-on-failure in Phase 1: hardware encoder failure stays an error.
    pref_method = 0;
    fake_dummy_uid = 0x200;
    rp_paired = 0x200;
    usb_on = 0;
    usb_probes = 0;
    bc_set_usb_probe(usb_probe);
    assert(!bc_needs_pairing() && !bc_video_h265() && !strcmp(bc_controller(), "ok"));
    reset(H_NORMAL);
    assert(bc_start() == 0);
    WAIT(!strcmp(bc_state(), "live"), 5000);
    pref_method = 1; // Changing pref mid-stream does not switch a running wireless Go Live.
    assert(!bc_needs_pairing() && !bc_video_h265() && !strcmp(bc_controller(), "ok"));
    assert(bc_start() == 0 && launches == 1);
    bc_stop();
    check_stopped_clean();
    WAIT(bc_needs_pairing(), 2000); // Stopped: next Go Live now sees paired dummy -> Remote Play.
    assert(bc_video_h265());
    pref_h265 = 0;
    assert(!bc_video_h265());
    pref_method = 0;
    reset(H_RECOVER_ERROR);
    WAIT(bc_start() == 0, 2000);
    WAIT(!strcmp(bc_state(), "error"), 5000);
    assert(!strcmp(bc_error(), "The encoder could not reopen.") && launches == 1 && usb_probes == 0);
    check_stopped_clean();

    // Paired dummy + Remote Play selected: allowed without USB pad and never 'mine', even when
    // the dummy is physically in front.
    pref_method = 1;
    fake_dummy_uid = 0x200;
    fake_fg_raw = 0x200;
    rp_paired = 0x200;
    usb_on = 0;
    usb_probes = 0;
    fallback_logs = 0;
    bc_set_usb_probe(usb_probe);
    WAIT(bc_needs_pairing(), 2000);
    assert(!strcmp(bc_controller(), "ok"));
    assert(!bc_rp_is_mine(0x200, 0x200) && !bc_rp_is_mine(0x200, 5));
    assert(bc_rp_is_mine(5, 5) && !bc_rp_is_mine(5, 6));
    reset(H_NORMAL);
    WAIT(bc_start() == 0, 2000);
    WAIT(!strcmp(bc_state(), "error"), 5000);
    // Reaches Remote Play run() (host stub) rather than failing on missing USB DualSense.
    assert(!strcmp(bc_error(), "Broadcasting needs the console."));
    assert(launches == 0 && usb_probes == 0 && fallback_logs == 0 && bc_holds_controller() == 0);
    assert(!bc_dummy_active() && !strcmp(bc_notice(), ""));
    check_stopped_clean();

    // Target selection changing right after backend approval must not re-read rp_used() or
    // switch a dummy-approved Remote Play start to a real user / USB requirement.
    pref_method = 1;
    fake_dummy_uid = 0x200;
    fake_fg_raw = 5;
    rp_paired = 0x200;
    rp_used_flip_to = 5;
    rp_used_calls = 0;
    usb_on = 0;
    usb_probes = 0;
    fallback_logs = 0;
    bc_set_usb_probe(usb_probe);
    reset(H_NORMAL);
    WAIT(bc_start() == 0, 2000);
    WAIT(!strcmp(bc_state(), "error"), 5000);
    assert(!strcmp(bc_error(), "Broadcasting needs the console."));
    assert(rp_paired == 5 && rp_used_calls == 1);
    assert(launches == 0 && usb_probes == 0 && fallback_logs == 0 && bc_holds_controller() == 0);
    check_stopped_clean();

    pref_method = 0;
    fake_dummy_uid = -1;
    fake_fg_raw = 5;
    rp_used_flip_to = -1;
    usb_on = 0;
    rp_paired = -1;
    cases += 9;

    printf("PASS: wireless backend: %d scenarios against a replayed console recording\n", cases);
    return 0;
}
