// SPDX-License-Identifier: AGPL-3.0-or-later
// Go Live (stream.h, docs/go-live.md). Two halves meet in `conn`:
//   - the stream thread runs the stream's voice websocket: identify, UDP setup, the
//     transport key and the DAVE group (group id rtc_server_id - 1), and asks the
//     console for a keyframe every three seconds;
//   - video arrives on the broadcast thread (Remote Play queues it to a sender):
//     DAVE-encrypt the whole frame, then RTP (H.264/H.265 at 90 kHz, Opus at 48 kHz),
//     then the transport seal with one nonce counter for both.
// Everything in conn that both halves touch is guarded by mlock.
// ponytail: no resume; a dropped stream connection ends the broadcast with an error.
#include "stream.h"
#include "json_num.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <dave/dave.h>
#include "broadcast.h"
#include "capture_proto.h"
#include "log.h"
#include "tls.h"
#include "voice.h"
#include "voice_proto.h"
#include "ws.h"

#define IDS 32
#define MAX_USERS 99 // a call's limit (voice.c)
#define PT_OPUS 120
#define PT_H264 101
#define PT_H264_RTX 102
#define PT_H265 103
#define PT_H265_RTX 104
#define RTP_MTU VOICE_VIDEO_MTU // largest NAL or FU fragment data
// The playout-delay header extension the reference clients put on video: with it Discord's
// stream server drops every video packet (2026-10-28, error 2012 on viewers).
#define VIDEO_EXT 0

typedef struct {
    unsigned gen; // the stream_start it serves (see gen below)
    char endpoint[256], token[256], server_id[IDS], user_id[IDS], session_id[64];
    ws_conn ws;
    int udp;
    uint32_t audio_ssrc, video_ssrc, rtx_ssrc;
    uint8_t key[32];
    int64_t seq_ack, hb_ms, next_hb, hb_sent;
    int hb_acked, healthy, announced;
    int dave_version, pending_version, dave_ready;
    int readds; // consecutive MLS re-add requests, capped at three
    DAVESessionHandle dave;
    DAVEEncryptorHandle enc;
    uint8_t ext_sender[512];
    size_t ext_sender_len;
    char users[MAX_USERS][IDS];
    int n_users;
    // the media half (mlock)
    int video_h265, video_pt, video_rtx_pt; // immutable backend codec snapshot
    int encrypt_error_logged;
    int64_t last_encrypt_error_ms;
    int media_ok, need_idr; // need_idr: viewers start from a keyframe, so P-frames wait
    uint16_t seq_a, seq_v, seq_rtx;
    uint32_t ts_a, ts_v, counter;
    _Atomic int spent; // the 32-bit GCM nonce is nearly used up: the stream must end
    int64_t t0;
    unsigned sent_frames, sent_packets, sent_audio, dropped;
    int send_error_logged;
    int64_t last_send_error_ms;
    uint64_t video_loss_seq;
    uint64_t video_bytes; // encoded video since the last 5 s line (the encoder's real rate)
    voice_rtx_cache rtx;
    int64_t rtx_window_ms;
    unsigned rtx_window_video, rtx_window_attempts;
    // Frame pacing diagnosis (capture_proto.h cap_gap_bucket): gaps between frames handed to
    // on_video, gaps between the RTP timestamps sent, the longest send (us), per 5 s
    unsigned in_gaps[CAP_GAP_BUCKETS], ts_gaps[CAP_GAP_BUCKETS];
    int64_t last_in_us, last_ts_us, longest_send_us;
    // What viewers report back (RTCP), read by serve() and logged every 5 s
    rtcp_stats rtcp_v;
    unsigned rtcp_in, rtcp_bad;
    unsigned rtx_sent, rtx_missed;
    char err[200];
} conn;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;  // the gateway side below
static pthread_cond_t stopped_cond = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t mlock = PTHREAD_MUTEX_INITIALIZER; // conn's shared part, DAVE
static char state[16] = "off", error[200];
static int want, running, viewers;
// This generation's STREAM_CREATE came. Until it does, a STREAM_DELETE for the same key is
// the previous stream's (stopped and started again at once), not this one's.
static int created;
// Each stream_start is a generation: a connection ending after Go Live was stopped and
// started again (same key) must not take the new stream down with it.
static unsigned gen;
static char guild[IDS], channel[IDS], self[IDS], session[64], key_[160];
static char rtc_server[IDS], endpoint[256], token[256];
static cJSON *gw_queue[4];
static int gw_count;
static conn *media; // the live connection, for the frame senders (mlock)
static uint64_t media_id, next_media_id; // unique per published media connection (mlock)
static uint8_t sps_pps[512];
static size_t sps_pps_len; // the latest parameter sets (mlock)
static int sps_pps_h265;

#define VIDEO_QUEUE_CAP 6
struct queued_video {
    uint8_t *au;
    size_t n;
    int64_t arrived_us;
    uint64_t id, seq;
    int h265;
};
// Never nest this lock with mlock: chiaki only copies/enqueues, never waits on sends/DAVE.
static pthread_mutex_t video_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t video_cond = PTHREAD_COND_INITIALIZER;
static struct queued_video video_queue[VIDEO_QUEUE_CAP];
static unsigned video_head, video_count, video_dropped;
static uint64_t video_id, video_seq, video_loss_seq;
static int video_active;
static uint8_t video_ps[512];
static size_t video_ps_len; // parameter-only AUs can arrive before the stream worker exists
static int video_ps_h265;

static int64_t mono_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void copy(char *dst, size_t cap, const char *src)
{
    snprintf(dst, cap, "%s", src ? src : "");
}

static const char *str(cJSON *o, const char *k)
{
    cJSON *v = cJSON_GetObjectItem(o, k);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}

static int64_t num(cJSON *o, const char *k)
{
    cJSON *v = cJSON_GetObjectItem(o, k);
    return cJSON_IsNumber(v) ? (int64_t)v->valuedouble : cJSON_IsString(v) ? strtoll(v->valuestring, NULL, 10) : 0;
}

// lock held.
static void set_state_locked(const char *s, const char *why)
{
    copy(state, sizeof state, s);
    if (why)
        copy(error, sizeof error, why);
}

const char *stream_state(void)
{
    // A literal, so that what the caller compares never changes under it.
    static const char *const names[] = {"off", "starting", "live", "error"};
    const char *r = "off";
    pthread_mutex_lock(&lock);
    for (unsigned i = 0; i < sizeof names / sizeof *names; i++)
        if (strcmp(state, names[i]) == 0)
            r = names[i];
    pthread_mutex_unlock(&lock);
    return r;
}

const char *stream_error(void)
{
    static _Thread_local char out[sizeof error];
    pthread_mutex_lock(&lock);
    memcpy(out, error, sizeof out);
    out[sizeof out - 1] = 0;
    pthread_mutex_unlock(&lock);
    return out;
}

// A call was joined or left: an earlier Go Live error (stream or capture) no longer applies.
void stream_forget_error(void)
{
    pthread_mutex_lock(&lock);
    if (strcmp(state, "error") == 0) {
        copy(state, sizeof state, "off");
        error[0] = 0;
    }
    pthread_mutex_unlock(&lock);
    bc_forget_error();
}

int stream_viewers(void)
{
    pthread_mutex_lock(&lock);
    const int v = viewers;
    pthread_mutex_unlock(&lock);
    return v;
}

// lock held. Return whether the unsent create was cancelled. If create was
// already taken, a local stop must still send delete to Discord.
static int gw_cancel_unsent_start_locked(void)
{
    if (gw_count && num(gw_queue[gw_count - 1], "op") == 22)
        cJSON_Delete(gw_queue[--gw_count]);
    if (gw_count && num(gw_queue[gw_count - 1], "op") == 18) {
        cJSON_Delete(gw_queue[--gw_count]);
        return 1;
    }
    return 0;
}

// lock held. Queues a gateway op for the gateway thread.
static void gw_push(int op, cJSON *d)
{
    if (op == 19 && gw_cancel_unsent_start_locked()) {
        cJSON_Delete(d);
        return;
    }
    cJSON *m = cJSON_CreateObject();
    cJSON_AddNumberToObject(m, "op", op);
    cJSON_AddItemToObject(m, "d", d);
    if (gw_count < 4)
        gw_queue[gw_count++] = m;
    else {
        LOG("stream: gateway queue full, dropped op %d", op);
        cJSON_Delete(m);
    }
}

void stream_forget_gateway(void)
{
    pthread_mutex_lock(&lock);
    while (gw_count)
        cJSON_Delete(gw_queue[--gw_count]);
    pthread_mutex_unlock(&lock);
}

int stream_gateway_pending(void)
{
    pthread_mutex_lock(&lock);
    int n = gw_count;
    pthread_mutex_unlock(&lock);
    return n;
}

cJSON *stream_take_gateway(void)
{
    pthread_mutex_lock(&lock);
    cJSON *m = NULL;
    if (gw_count) {
        m = gw_queue[0];
        memmove(gw_queue, gw_queue + 1, (size_t)--gw_count * sizeof *gw_queue);
    }
    pthread_mutex_unlock(&lock);
    return m;
}

// ---- media: frames from the broadcast -------------------------------------------

// mlock held. RTX shares the nonce space with both original media streams.
static int send_packet(conn *c, const uint8_t *plain, size_t n)
{
    uint8_t out[12 + 8 + RTP_MTU + 3 + 32];
    if (c->counter >= 0xFFFF0000u) { // a 32-bit nonce must never repeat (about 24 days of stream)
        c->dropped++;
        c->spent = 1; // serve() ends the stream with a reason
        return 0;
    }
    size_t len = voice_gcm_seal(c->key, c->counter++, plain, n, out, sizeof out);
    // Audio also uses this socket; never wait for a full send buffer.
    const ssize_t sent = len ? send(c->udp, out, len, MSG_DONTWAIT) : -1;
    const int send_errno = len && sent < 0 ? errno : EIO;
    if (len && sent == (ssize_t)len) {
        c->sent_packets++;
        return 1;
    }
    c->dropped++;
    const int64_t now = mono_ms();
    if (!c->send_error_logged || now - c->last_send_error_ms >= 5000) {
        c->send_error_logged = 1;
        c->last_send_error_ms = now;
        LOG("stream: send failed: errno %d (%s), %u dropped so far", send_errno, strerror(send_errno), c->dropped);
    }
    return 0;
}

// mlock held. Independent of logging, so a delayed log cannot extend the RTX budget.
static void rtx_window(conn *c, int64_t now)
{
    if (now - c->rtx_window_ms >= 5000) {
        c->rtx_window_ms = now;
        c->rtx_window_video = c->rtx_window_attempts = 0;
    }
}

// mlock held. One RTP packet: header (+ the playout-delay extension on video), payload,
// sealed with the connection's transport key. Cache the payload after DAVE, before transport encryption.
static void send_rtp(conn *c, int pt, uint32_t ssrc, uint16_t seq, uint32_t ts, int marker, int ext,
                     const uint8_t *p, size_t n)
{
    uint8_t plain[12 + 8 + RTP_MTU + 3];
    size_t h = 12;
    if (n > sizeof plain - h - 8)
        return;
    plain[0] = ext ? 0x90 : 0x80;
    plain[1] = (uint8_t)(pt | (marker ? 0x80 : 0));
    plain[2] = (uint8_t)(seq >> 8), plain[3] = (uint8_t)seq;
    plain[4] = (uint8_t)(ts >> 24), plain[5] = (uint8_t)(ts >> 16), plain[6] = (uint8_t)(ts >> 8), plain[7] = (uint8_t)ts;
    plain[8] = (uint8_t)(ssrc >> 24), plain[9] = (uint8_t)(ssrc >> 16), plain[10] = (uint8_t)(ssrc >> 8),
    plain[11] = (uint8_t)ssrc;
    if (ext) { // one-byte header extension: ID 5 playout delay, min = max = 0
        static const uint8_t e[8] = {0xbe, 0xde, 0x00, 0x01, 0x52, 0x00, 0x00, 0x00};
        memcpy(plain + 12, e, 8);
        h += 8;
    }
    memcpy(plain + h, p, n);
    // Cached before the send: a packet the socket refused left a gap a NACK can still fill.
    if (pt == c->video_pt)
        voice_rtx_store(&c->rtx, seq, ts, marker, p, n);
    if (send_packet(c, plain, h + n) && pt == c->video_pt) {
        rtx_window(c, mono_ms());
        c->rtx_window_video++;
    }
}

// Pacing (2026-11-09): a keyframe is 120-450 KB, 100-370 packets, and was sent in one burst
// every second; viewers on a Wi-Fi console saw hiccups. Video now leaves in batches of
// PACE_BATCH packets at no more than PACE_BITS_PER_S, with mlock released between batches so
// sound keeps flowing. ponytail: fixed cap, the knob to tune if Wi-Fi still drops bursts.
#define KEY_EVERY_MS 3000 // a keyframe at least this often (and whenever a viewer asks)
#define PACE_BATCH 8
// 80 Mbit/s (was 40): a 200 KB keyframe at 40 took 45-68 ms, over a 33 ms frame period, and
// delayed the next frame (console 2026-11-10). At 80 it leaves in about 25 ms.
#define PACE_BITS_PER_S 80000000LL

struct video_out {
    conn *c;
    uint64_t media_id;
    uint32_t ts;
    unsigned in_batch;
    int gone;         // the connection ended while mlock was released: send nothing more
    int64_t next_us;  // when the next batch may leave
};

static int64_t mono_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

static void emit_video(void *user, const uint8_t *payload, size_t len, int marker)
{
    struct video_out *v = user;
    if (v->gone)
        return;
    if (v->in_batch == PACE_BATCH) {
        v->in_batch = 0;
        conn *c = v->c;
        pthread_mutex_unlock(&mlock);
        const int64_t now = mono_us();
        if (v->next_us > now)
            usleep((useconds_t)(v->next_us - now));
        else
            v->next_us = now; // behind (or first batch): no catch-up burst
        v->next_us += PACE_BATCH * (RTP_MTU + 40) * 8 * 1000000LL / PACE_BITS_PER_S;
        pthread_mutex_lock(&mlock);
        if (media != c || media_id != v->media_id || !c->media_ok) { // compared, never dereferenced, once it may be gone
            v->gone = 1;
            return;
        }
    }
    v->in_batch++;
    send_rtp(v->c, v->c->video_pt, v->c->video_ssrc, v->c->seq_v++, v->ts, marker, VIDEO_EXT, payload, len);
}

// mlock held (released and retaken between batches). RFC 6184 / 7798: a NAL up to
// RTP_MTU whole, a larger one fragmented. Returns 0 if the connection ended meanwhile: then c
// must not be touched.
static int send_frame_rtp(conn *c, const uint8_t *f, size_t n, uint32_t ts)
{
    static int64_t next_us; // shared across frames, so back-to-back frames keep the pace (mlock)
    // Start on a batch boundary so a frame's first packets keep the pace too.
    struct video_out v = {c, media_id, ts, PACE_BATCH, 0, next_us};
    if (c->video_h265)
        h265_packetize(f, n, RTP_MTU, emit_video, &v);
    else
        h264_packetize(f, n, RTP_MTU, emit_video, &v);
    next_us = v.next_us;
    return !v.gone;
}

// serve()'s thread only. No cached packet pointer survives the lock.
static void retransmit(conn *c, const uint16_t *nacks, size_t n)
{
    pthread_mutex_lock(&mlock);
    const uint64_t id = media_id;
    if (media == c && id && c->media_ok && c->rtx_ssrc) {
        const int64_t now = mono_ms();
        rtx_window(c, now);
        unsigned in_batch = 0;
        for (size_t i = 0; i < n; i++) {
            // Paced like the video itself (PACE_BATCH at PACE_BITS_PER_S), mlock released between
            // batches so sound and frames keep flowing; the conn may end meanwhile.
            if (in_batch == PACE_BATCH) {
                in_batch = 0;
                pthread_mutex_unlock(&mlock);
                usleep((useconds_t)(PACE_BATCH * (RTP_MTU + 40) * 8 * 1000000LL / PACE_BITS_PER_S));
                pthread_mutex_lock(&mlock);
                if (media != c || media_id != id || !c->media_ok)
                    break;
            }
            voice_rtx_packet *p = voice_rtx_find(&c->rtx, nacks[i]);
            if (!p) {
                c->rtx_missed++;
                continue;
            }
            if ((p->last_rtx_ms >= 0 && now - p->last_rtx_ms < 100) ||
                c->rtx_window_attempts >= c->rtx_window_video / 4)
                continue;
            uint8_t plain[14 + RTP_MTU + 3];
            size_t len = voice_rtx_build(p, c->video_rtx_pt, c->rtx_ssrc, c->seq_rtx, plain, sizeof plain);
            if (!len)
                continue;
            c->seq_rtx++;
            p->last_rtx_ms = now;
            c->rtx_window_attempts++; // failed sends consume the budget too
            in_batch++;
            if (send_packet(c, plain, len))
                c->rtx_sent++;
        }
    }
    pthread_mutex_unlock(&mlock);
}

// serve()'s thread only. Discord's media server sends receiver reports, NACKs, PLIs and REMB
// to our UDP socket; nothing else reads it after IP discovery. Retransmits NACKs and returns
// whether a viewer asked for a keyframe (PLI or FIR) in what was read.
static int read_rtcp(conn *c)
{
    const unsigned asked = c->rtcp_v.pli + c->rtcp_v.fir;
    uint8_t in[1500], plain[1500];
    for (int i = 0; i < 64; i++) {
        ssize_t n = recv(c->udp, in, sizeof in, MSG_DONTWAIT);
        if (n <= 0)
            break;
        if (n < 8 || in[1] < 200 || in[1] > 206) // RTP or anything else: not a report
            continue;
        c->rtcp_in++;
        size_t m = voice_gcm_open_rtcp(c->key, in, (size_t)n, plain, sizeof plain);
        uint16_t nacks[RTCP_NACK_MAX];
        size_t n_nacks;
        if (!m || rtcp_parse_nacks(plain, m, c->video_ssrc, &c->rtcp_v, nacks, RTCP_NACK_MAX, &n_nacks))
            c->rtcp_bad++;
        else if (n_nacks)
            retransmit(c, nacks, n_nacks);
    }
    return c->rtcp_v.pli + c->rtcp_v.fir != asked;
}

static int nal_type(const uint8_t *nal, size_t len, int h265)
{
    return len < (h265 ? 2u : 1u) ? -1 : h265 ? (nal[0] >> 1) & 0x3f : nal[0] & 0x1f;
}

static int nal_slice(int t, int h265)
{
    return h265 ? t >= 0 && t < 32 : t == 1 || t == 5;
}

static int nal_ps(int t, int h265)
{
    return h265 ? t == 32 || t == 33 || t == 34 : t == 7 || t == 8;
}

static void process_video(const uint8_t *au, size_t n, int h265, int64_t arrived_us,
                          uint64_t expected_id, uint64_t seq, uint64_t loss_seq, unsigned dropped)
{
    // Which NAL types the access unit holds; AUDs are left out of what is sent.
    int has_slice = 0, has_idr = 0, has_ps = 0;
    size_t pos = 0, len, nals = 0, payload = 0;
    const uint8_t *nal;
    while ((nal = h264_next_nal(au, n, &pos, &len)) && len) {
        const int t = nal_type(nal, len, h265);
        nals++;
        payload += len;
        has_slice |= nal_slice(t, h265);
        has_idr |= h265 ? t == 19 || t == 20 || t == 21 : t == 5;
        has_ps |= nal_ps(t, h265);
    }
    pthread_mutex_lock(&mlock);
    // Invalidate from the running broadcast, never from an old queued frame's tag.
    const int current_h265 = bc_video_h265();
    if (sps_pps_h265 != current_h265) {
        sps_pps_len = 0;
        sps_pps_h265 = current_h265;
    }
    if (h265 != current_h265) {
        pthread_mutex_unlock(&mlock);
        return;
    }
    if (has_ps && !has_slice) { // Remote Play sends parameter sets as a frame of their own
        if (n <= sizeof sps_pps) {
            memcpy(sps_pps, au, n);
            sps_pps_len = n;
        }
    }
    conn *c = media;
    if (!c || media_id != expected_id || h265 != c->video_h265) {
        pthread_mutex_unlock(&mlock);
        return;
    }
    c->dropped += dropped;
    if (seq && loss_seq != c->video_loss_seq) {
        c->video_loss_seq = loss_seq;
        c->need_idr = 1;
    }
    if (!c->media_ok || !has_slice || (seq && seq <= loss_seq) || (c->need_idr && !has_idr)) {
        pthread_mutex_unlock(&mlock);
        return;
    }
    // Late viewers need VPS/SPS/PPS (H.265) or SPS/PPS (H.264) before keys.
    size_t extra = has_idr && !has_ps ? sps_pps_len : 0;
    size_t extra_nals = 2; // preserve H.264's original DAVE headroom
    if (h265) {
        extra_nals = 0;
        pos = 0;
        while (h264_next_nal(sps_pps, extra, &pos, &len))
            extra_nals++;
        if (extra_nals < 3)
            extra_nals = 3;
    }
    // Rebuilt with 4-byte start codes; Remote Play puts 3-byte ones between slices.
    uint8_t *frame = malloc(extra + payload + 4 * nals);
    size_t m = 0;
    if (frame) {
        memcpy(frame, sps_pps, extra);
        m = extra;
        pos = 0;
        while ((nal = h264_next_nal(au, n, &pos, &len)) && len) {
            const int t = nal_type(nal, len, h265);
            if (t < 0 || t == (h265 ? 35 : 9))
                continue;
            static const uint8_t sc[4] = {0, 0, 0, 1};
            memcpy(frame + m, sc, 4);
            memcpy(frame + m + 4, nal, len);
            m += 4 + len;
        }
    }
    uint8_t *out = NULL;
    size_t out_len = m;
    if (frame && c->dave_version > 0) {
        // libdave's estimate leaves 64 bytes for the trailer, but the trailer lists every
        // NAL's clear range (~4 bytes each) and Remote Play's IDRs carry ~25 slices.
        size_t cap = daveEncryptorGetMaxCiphertextByteSize(c->enc, DAVE_MEDIA_TYPE_VIDEO, m) + 8 * (nals + extra_nals);
        out = malloc(cap);
        if (!out || daveEncryptorEncrypt(c->enc, DAVE_MEDIA_TYPE_VIDEO, c->video_ssrc, frame, m, out, cap,
                                         &out_len) != DAVE_ENCRYPTOR_RESULT_CODE_SUCCESS) {
            free(out);
            out = NULL;
            c->dropped++;
            if (h265) {
                const int64_t now = mono_ms();
                if (!c->encrypt_error_logged || now - c->last_encrypt_error_ms >= 5000) {
                    c->encrypt_error_logged = 1;
                    c->last_encrypt_error_ms = now;
                    LOG("stream: DAVE %s encrypt failed, %zu NALs (%zu cached parameters), %zu bytes",
                        "H265", nals + extra_nals, extra_nals, m);
                }
            }
        }
    }
    const uint8_t *send_buf = c->dave_version > 0 ? out : frame;
    int w = 0, h = 0, fps = 0;
    bc_profile(&w, &h, &fps);
    const int64_t period = fps > 0 ? 1000000 / fps : 33333, stamp_us = mono_us();
    if (c->last_in_us)
        c->in_gaps[cap_gap_bucket(arrived_us - c->last_in_us, period)]++;
    c->last_in_us = arrived_us;
    if (send_buf) {
        // Remote Play hands frames over in bursts (console test 2026-12-10: 10-20% of frames off
        // cadence), and viewers play by RTP time: keep frames that arrive on time or catch up on
        // the frame period; a late frame (over half a period) or a run-away lead resyncs to arrival.
        int64_t rtp_us = arrived_us;
        uint32_t rtp_ts = (uint32_t)(rtp_us * 90 / 1000 - c->t0 * 90);
        if (c->last_ts_us) {
            const int64_t expect = c->last_ts_us + period;
            if (arrived_us < expect + period / 2 && expect < arrived_us + 2 * period) {
                rtp_us = expect;
                rtp_ts = c->ts_v + (fps > 0 ? 90000 / fps : 3000);
            } else if (arrived_us <= c->last_ts_us) {
                rtp_us = c->last_ts_us + 1000;
                rtp_ts = c->ts_v + 90;
            }
            c->ts_gaps[cap_gap_bucket(rtp_us - c->last_ts_us, period)]++;
        }
        c->last_ts_us = rtp_us;
        c->ts_v = rtp_ts;
        if (send_frame_rtp(c, send_buf, out_len, rtp_ts)) {
            c->need_idr = 0;
            c->sent_frames++;
            c->video_bytes += n;
            if (mono_us() - stamp_us > c->longest_send_us)
                c->longest_send_us = mono_us() - stamp_us;
        }
    }
    pthread_mutex_unlock(&mlock);
    free(frame);
    free(out);
}

// video_lock held. A missing access unit breaks prediction until a later IDR.
static void video_lost(uint64_t seq)
{
    if (seq > video_loss_seq)
        video_loss_seq = seq;
    video_dropped++;
}

static void on_video(const uint8_t *au, size_t n, int keyframe)
{
    (void)keyframe;
    const int64_t arrived_us = mono_us();
    const int h265 = bc_video_h265();
    if (bc_paced()) { // wireless already owns a sending thread
        pthread_mutex_lock(&mlock);
        const uint64_t id = media_id;
        pthread_mutex_unlock(&mlock);
        process_video(au, n, h265, arrived_us, id, 0, 0, 0);
        return;
    }
    // Remote Play can send its only parameter sets before Discord opens a connection.
    size_t pos = 0, len;
    const uint8_t *nal;
    int has_ps = 0, has_slice = 0;
    while ((nal = h264_next_nal(au, n, &pos, &len)) && len) {
        const int type = nal_type(nal, len, h265);
        has_ps |= nal_ps(type, h265);
        has_slice |= nal_slice(type, h265);
    }
    int lost = 0;
    pthread_mutex_lock(&video_lock);
    const int current_h265 = bc_video_h265();
    if (video_ps_h265 != current_h265) {
        video_ps_len = 0;
        video_ps_h265 = current_h265;
    }
    if (h265 != current_h265) {
        pthread_mutex_unlock(&video_lock);
        return;
    }
    if (has_ps && !has_slice && n <= sizeof video_ps) {
        memcpy(video_ps, au, n);
        video_ps_len = n;
    } else if (video_active) {
        const uint64_t seq = ++video_seq;
        uint8_t *copy = malloc(n);
        if (copy) {
            memcpy(copy, au, n);
            if (video_count == VIDEO_QUEUE_CAP) {
                struct queued_video *old = &video_queue[video_head];
                video_lost(old->seq);
                free(old->au);
                video_head = (video_head + 1) % VIDEO_QUEUE_CAP;
                video_count--;
                lost = 1;
            }
            video_queue[(video_head + video_count++) % VIDEO_QUEUE_CAP] =
                (struct queued_video){copy, n, arrived_us, video_id, seq, h265};
        } else {
            video_lost(seq);
            lost = 1;
        }
        pthread_cond_signal(&video_cond);
    }
    pthread_mutex_unlock(&video_lock);
    if (lost)
        bc_request_keyframe();
}

static void *video_main(void *unused)
{
    (void)unused;
    pthread_mutex_lock(&video_lock);
    while (video_active) {
        while (video_active && !video_count)
            pthread_cond_wait(&video_cond, &video_lock);
        if (!video_active)
            break;
        struct queued_video f = video_queue[video_head];
        video_head = (video_head + 1) % VIDEO_QUEUE_CAP;
        video_count--;
        const uint64_t loss = video_loss_seq;
        const unsigned dropped = video_dropped;
        video_dropped = 0;
        uint8_t ps[sizeof video_ps];
        const size_t ps_len = video_ps_len;
        const int ps_h265 = video_ps_h265;
        memcpy(ps, video_ps, ps_len);
        pthread_mutex_unlock(&video_lock);
        if (ps_len)
            process_video(ps, ps_len, ps_h265, f.arrived_us, f.id, 0, 0, 0);
        process_video(f.au, f.n, f.h265, f.arrived_us, f.id, f.seq, loss, dropped);
        free(f.au);
        pthread_mutex_lock(&video_lock);
    }
    pthread_mutex_unlock(&video_lock);
    return NULL;
}

// stream_main owns the worker lifetime; called without mlock.
static unsigned video_stop(pthread_t thread)
{
    pthread_mutex_lock(&video_lock);
    video_active = 0;
    pthread_cond_signal(&video_cond);
    pthread_mutex_unlock(&video_lock);
    pthread_join(thread, NULL);
    pthread_mutex_lock(&video_lock);
    while (video_count) {
        free(video_queue[video_head].au);
        video_head = (video_head + 1) % VIDEO_QUEUE_CAP;
        video_count--;
    }
    const unsigned dropped = video_dropped;
    video_dropped = 0;
    pthread_mutex_unlock(&video_lock);
    return dropped;
}

static void on_audio(const uint8_t *opus, size_t n)
{
    pthread_mutex_lock(&mlock);
    conn *c = media;
    if (c && c->media_ok) {
        uint8_t body[1500];
        const uint8_t *p = opus;
        size_t m = n;
        if (c->dave_version > 0) {
            size_t cap = daveEncryptorGetMaxCiphertextByteSize(c->enc, DAVE_MEDIA_TYPE_AUDIO, n);
            if (cap > sizeof body || daveEncryptorEncrypt(c->enc, DAVE_MEDIA_TYPE_AUDIO, c->audio_ssrc, opus, n, body,
                                                          cap, &m) != DAVE_ENCRYPTOR_RESULT_CODE_SUCCESS)
                p = NULL;
            else
                p = body;
        }
        // The clock, not the count, so dropped frames do not pull the sound behind the picture;
        // never less than a frame on, so frames arriving together keep their order.
        const uint32_t clock = (uint32_t)((mono_ms() - c->t0) * 48);
        if ((int32_t)(clock - c->ts_a) > 0)
            c->ts_a = clock;
        if (p) {
            send_rtp(c, PT_OPUS, c->audio_ssrc, c->seq_a++, c->ts_a, 0, 0, p, m);
            c->sent_audio++;
        }
        c->ts_a += 480; // 10 ms at 48 kHz
    }
    pthread_mutex_unlock(&mlock);
}

static const bc_sink sink = {.video = on_video, .audio = on_audio};

void stream_init(void)
{
    bc_set_sink(&sink);
}

// ---- the stream connection ------------------------------------------------------

static int send_text(conn *c, cJSON *m)
{
    char *s = cJSON_PrintUnformatted(m);
    cJSON_Delete(m);
    int r = s ? ws_send(&c->ws, WS_TEXT, s, strlen(s)) : -1;
    free(s);
    return r;
}

static int send_plain(conn *c, char *s)
{
    int r = s ? ws_send(&c->ws, WS_TEXT, s, strlen(s)) : -1;
    free(s);
    return r;
}

static cJSON *op(int n, cJSON **d)
{
    cJSON *m = cJSON_CreateObject();
    cJSON_AddNumberToObject(m, "op", n);
    *d = cJSON_AddObjectToObject(m, "d");
    return m;
}

static int send_bin(conn *c, int code, const uint8_t *p, size_t n)
{
    uint8_t *buf = malloc(n + 1);
    if (!buf)
        return -1;
    size_t k = voice_bin_build(buf, n + 1, code, p, n);
    int r = k ? ws_send(&c->ws, WS_BINARY, buf, k) : -1;
    free(buf);
    return r;
}

static int identify(conn *c)
{
    cJSON *d, *m = op(0, &d);
    cJSON_AddStringToObject(d, "server_id", c->server_id);
    cJSON_AddStringToObject(d, "user_id", c->user_id);
    cJSON_AddStringToObject(d, "session_id", c->session_id);
    cJSON_AddStringToObject(d, "token", c->token);
    cJSON_AddTrueToObject(d, "video");
    cJSON *s = cJSON_CreateObject();
    cJSON_AddStringToObject(s, "type", "screen");
    cJSON_AddStringToObject(s, "rid", "100");
    cJSON_AddNumberToObject(s, "quality", 100);
    cJSON_AddItemToArray(cJSON_AddArrayToObject(d, "streams"), s);
    cJSON_AddNumberToObject(d, "max_dave_protocol_version", daveMaxSupportedProtocolVersion());
    return send_text(c, m);
}

// Op 12: the video stream on (with its size) or off.
static int video_attributes(conn *c, int on)
{
    cJSON *d, *m = op(12, &d);
    cJSON_AddNumberToObject(d, "audio_ssrc", c->audio_ssrc);
    cJSON_AddNumberToObject(d, "video_ssrc", on ? c->video_ssrc : 0);
    cJSON_AddNumberToObject(d, "rtx_ssrc", on ? c->rtx_ssrc : 0);
    cJSON *streams = cJSON_AddArrayToObject(d, "streams");
    if (on) {
        cJSON *s = cJSON_CreateObject();
        cJSON_AddStringToObject(s, "type", "video");
        cJSON_AddStringToObject(s, "rid", "100");
        cJSON_AddNumberToObject(s, "ssrc", c->video_ssrc);
        cJSON_AddTrueToObject(s, "active");
        cJSON_AddNumberToObject(s, "quality", 100);
        cJSON_AddNumberToObject(s, "rtx_ssrc", c->rtx_ssrc);
        int w, h, fps;
        bc_profile(&w, &h, &fps);
        cJSON_AddNumberToObject(s, "max_bitrate", h >= 1080 ? 20000000 : 10000000);
        cJSON_AddNumberToObject(s, "max_framerate", fps);
        cJSON *r = cJSON_AddObjectToObject(s, "max_resolution");
        cJSON_AddStringToObject(r, "type", "fixed");
        cJSON_AddNumberToObject(r, "width", w);
        cJSON_AddNumberToObject(r, "height", h);
        cJSON_AddItemToArray(streams, s);
    }
    return send_text(c, m);
}

static int select_protocol(conn *c, const char *address, uint16_t port)
{
    cJSON *d, *m = op(1, &d);
    cJSON_AddStringToObject(d, "protocol", "udp");
    cJSON *data = cJSON_AddObjectToObject(d, "data");
    cJSON_AddStringToObject(data, "address", address);
    cJSON_AddNumberToObject(data, "port", port);
    cJSON_AddStringToObject(data, "mode", VOICE_MODE_GCM);
    cJSON *codecs = cJSON_AddArrayToObject(d, "codecs");
    cJSON *a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "name", "opus");
    cJSON_AddStringToObject(a, "type", "audio");
    cJSON_AddNumberToObject(a, "priority", 1000);
    cJSON_AddNumberToObject(a, "payload_type", PT_OPUS);
    cJSON_AddItemToArray(codecs, a);
    cJSON *v = cJSON_CreateObject();
    cJSON_AddStringToObject(v, "name", c->video_h265 ? "H265" : "H264");
    cJSON_AddStringToObject(v, "type", "video");
    cJSON_AddNumberToObject(v, "priority", 1000);
    cJSON_AddNumberToObject(v, "payload_type", c->video_pt);
    cJSON_AddNumberToObject(v, "rtx_payload_type", c->video_rtx_pt);
    cJSON_AddTrueToObject(v, "encode");
    cJSON_AddTrueToObject(v, "decode");
    cJSON_AddItemToArray(codecs, v);
    return send_text(c, m);
}

static int udp_open(conn *c, const char *ip, int port)
{
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    if (inet_pton(AF_INET, ip, &a.sin_addr) != 1)
        return -1;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return -1;
    struct timeval tv = {.tv_sec = 1};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    int buf = 1 << 20; // a keyframe goes out as one burst of packets
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf, sizeof buf);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) {
        close(fd);
        return -1;
    }
    c->udp = fd;
    return 0;
}

static int discover(conn *c, char address[64], uint16_t *port)
{
    uint8_t req[74], rep[74];
    voice_ip_discovery_request(req, c->audio_ssrc);
    for (int i = 0; i < 5; i++) {
        if (send(c->udp, req, sizeof req, 0) != (ssize_t)sizeof req)
            return -1;
        ssize_t n = recv(c->udp, rep, sizeof rep, 0);
        if (n == (ssize_t)sizeof rep && voice_ip_discovery_parse(rep, sizeof rep, address, port) == 0)
            return 0;
    }
    return -1;
}

static int fatal(conn *c, const char *msg)
{
    copy(c->err, sizeof c->err, msg);
    return -2;
}

// mlock held. Media may flow once the transport key is in and, with DAVE, our key is.
static void update_media(conn *c)
{
    int ok = c->healthy;
    if (ok && c->dave_version > 0) {
        DAVEKeyRatchetHandle r = c->dave_ready ? daveSessionGetKeyRatchet(c->dave, c->user_id) : NULL;
        if (r) {
            daveEncryptorSetKeyRatchet(c->enc, r);
            daveKeyRatchetDestroy(r);
        }
        // A new group (op 24, epoch 1) clears dave_ready: the old key must not be used.
        ok = c->dave_ready && (r != NULL || daveEncryptorHasKeyRatchet(c->enc));
    }
    if (!c->enc)
        ok = 0;
    if (ok && !c->media_ok) {
        LOG("stream: media on (DAVE %d)", c->dave_version);
        c->need_idr = 1;
    }
    c->media_ok = ok;
}

static void dave_failed(const char *source, const char *reason, void *user)
{
    (void)user;
    LOG("stream: DAVE %s: %s", source ? source : "?", reason ? reason : "?");
}

// mlock held.
static void dave_start(conn *c, int version)
{
    c->dave_version = c->pending_version = version;
    if (version <= 0)
        return;
    if (!c->dave)
        c->dave = daveSessionCreate(NULL, "", dave_failed, NULL);
    if (c->dave) {
        // The stream's MLS group is rtc_server_id - 1 (docs/go-live.md).
        daveSessionInit(c->dave, (uint16_t)version, strtoull(c->server_id, NULL, 10) - 1, c->user_id);
        if (c->ext_sender_len)
            daveSessionSetExternalSender(c->dave, c->ext_sender, c->ext_sender_len);
    }
}

static int send_key_package(conn *c)
{
    uint8_t *kp = NULL;
    size_t len = 0;
    pthread_mutex_lock(&mlock);
    if (c->dave)
        daveSessionGetMarshalledKeyPackage(c->dave, &kp, &len);
    pthread_mutex_unlock(&mlock);
    int r = kp ? send_bin(c, 26, kp, len) : 0;
    daveFree(kp);
    return r;
}

static int on_ready(conn *c, cJSON *d)
{
    c->audio_ssrc = (uint32_t)num(d, "ssrc");
    cJSON *s = cJSON_GetArrayItem(cJSON_GetObjectItem(d, "streams"), 0);
    c->video_ssrc = (uint32_t)num(s, "ssrc");
    c->rtx_ssrc = (uint32_t)num(s, "rtx_ssrc");
    int gcm = 0;
    cJSON *m;
    cJSON_ArrayForEach(m, cJSON_GetObjectItem(d, "modes"))
        gcm |= cJSON_IsString(m) && strcmp(m->valuestring, VOICE_MODE_GCM) == 0;
    if (!gcm || !c->video_ssrc)
        return fatal(c, "Discord's stream server offered no setup this build supports.");
    LOG("stream: ready, audio ssrc %u, video ssrc %u, rtx %u", c->audio_ssrc, c->video_ssrc, c->rtx_ssrc);
    const char *ip = str(d, "ip");
    char address[64];
    uint16_t port = 0;
    if (video_attributes(c, 0) != 0)
        return -1;
    if (!ip || udp_open(c, ip, (int)num(d, "port")) != 0 || discover(c, address, &port) != 0)
        return fatal(c, "Could not reach Discord's stream server.");
    return select_protocol(c, address, port) == 0 ? 0 : -1;
}

static int check_video_codec(conn *c, cJSON *d, int opcode)
{
    const char *video = str(d, "video_codec");
    const char *audio = str(d, "audio_codec");
    const cJSON *interval = cJSON_GetObjectItem(d, "keyframe_interval");
    LOG("stream: op %d video_codec=%s audio_codec=%s keyframe_interval=%g",
        opcode, video ? video : "(missing)", audio ? audio : "(missing)",
        cJSON_IsNumber(interval) ? interval->valuedouble : 0.0);
    if ((!video && opcode == 4) || (video && strcmp(video, c->video_h265 ? "H265" : "H264"))) {
        pthread_mutex_lock(&mlock);
        c->media_ok = 0; // no media after a mid-session codec change
        pthread_mutex_unlock(&mlock);
        return fatal(c, c->video_h265 ? "Discord did not accept H.265; turn it off in Settings."
                                     : "Discord's stream server did not take H.264.");
    }
    return 0;
}

static int on_session(conn *c, cJSON *d)
{
    if (check_video_codec(c, d, 4) != 0)
        return -2;
    cJSON *k = cJSON_GetObjectItem(d, "secret_key");
    if (cJSON_GetArraySize(k) != 32)
        return fatal(c, "Discord's stream server sent a bad key.");
    pthread_mutex_lock(&mlock);
    const uint64_t id = ++next_media_id;
    pthread_mutex_unlock(&mlock);
    // Publish the queue tag before media becomes ready; never nest video_lock and mlock.
    pthread_mutex_lock(&video_lock);
    video_id = id;
    pthread_mutex_unlock(&video_lock);
    pthread_mutex_lock(&mlock);
    for (int i = 0; i < 32; i++)
        c->key[i] = (uint8_t)json_item_int(cJSON_GetArrayItem(k, i), 0);
    dave_start(c, (int)num(d, "dave_protocol_version"));
    c->enc = daveEncryptorCreate();
    if (c->enc) {
        daveEncryptorAssignSsrcToCodec(c->enc, c->audio_ssrc, DAVE_CODEC_OPUS);
        daveEncryptorAssignSsrcToCodec(c->enc, c->video_ssrc, c->video_h265 ? DAVE_CODEC_H265 : DAVE_CODEC_H264);
        daveEncryptorSetPassthroughMode(c->enc, false);
    }
    c->t0 = mono_ms();
    c->healthy = 1;
    update_media(c);
    media = c;
    media_id = id;
    pthread_mutex_unlock(&mlock);
    LOG("stream: session up, video %s, DAVE version %d", c->video_h265 ? "H265" : "H264", c->dave_version);
    // Soundshare speaking, then the video on, before any media.
    if (send_plain(c, voice_json_speaking(2, c->audio_ssrc)) != 0 || video_attributes(c, 1) != 0)
        return -1;
    c->announced = 1;
    pthread_mutex_lock(&lock);
    if (c->gen == gen && want)
        set_state_locked("live", "");
    pthread_mutex_unlock(&lock);
    return send_key_package(c);
}

static size_t recognized(conn *c, const char *ids[MAX_USERS + 1])
{
    size_t n = 0;
    int me = 0;
    for (int i = 0; i < c->n_users; i++) {
        ids[n++] = c->users[i];
        me |= strcmp(c->users[i], c->user_id) == 0;
    }
    if (!me)
        ids[n++] = c->user_id;
    return n;
}

static void users_add(conn *c, const char *id)
{
    for (int i = 0; i < c->n_users; i++)
        if (strcmp(c->users[i], id) == 0)
            return;
    if (c->n_users < MAX_USERS)
        copy(c->users[c->n_users++], IDS, id);
}

static void users_remove(conn *c, const char *id)
{
    for (int i = 0; i < c->n_users; i++)
        if (strcmp(c->users[i], id) == 0) {
            memmove(c->users[i], c->users[i + 1], (size_t)(c->n_users - i - 1) * IDS);
            c->n_users--;
            return;
        }
}

static void dave_ready(conn *c)
{
    c->readds = 0;
    pthread_mutex_lock(&mlock);
    c->dave_ready = 1;
    update_media(c);
    pthread_mutex_unlock(&mlock);
    bc_request_keyframe(); // a new viewer needs a picture to start from
}

static void on_binary(conn *c, const uint8_t *msg, size_t len)
{
    voice_bin b;
    if (voice_bin_parse(msg, len, &b) != 0)
        return;
    if (b.seq >= 0)
        c->seq_ack = b.seq;
    LOG("stream: DAVE op %d, %zu bytes", b.op, b.len);
    if (b.op == 25) {
        if (b.len <= sizeof c->ext_sender) {
            memcpy(c->ext_sender, b.payload, b.len);
            c->ext_sender_len = b.len;
        }
        pthread_mutex_lock(&mlock);
        if (c->dave)
            daveSessionSetExternalSender(c->dave, b.payload, b.len);
        pthread_mutex_unlock(&mlock);
    } else if (b.op == 27 && c->dave && b.len >= 2) {
        const char *ids[MAX_USERS + 1];
        size_t n_ids = recognized(c, ids);
        uint8_t *out = NULL;
        size_t out_len = 0;
        pthread_mutex_lock(&mlock);
        daveSessionProcessProposals(c->dave, b.payload, b.len, ids, n_ids, &out, &out_len);
        pthread_mutex_unlock(&mlock);
        if (out && out_len)
            send_bin(c, 28, out, out_len);
        if (out)
            daveFree(out);
        if (out_len)
            dave_ready(c);
    } else if ((b.op == 29 || b.op == 30) && c->dave && b.len >= 2) {
        int64_t tid = b.payload[0] << 8 | b.payload[1];
        int failed, ignored = 0;
        pthread_mutex_lock(&mlock);
        if (b.op == 29) {
            DAVECommitResultHandle r = daveSessionProcessCommit(c->dave, b.payload + 2, b.len - 2);
            failed = !r || daveCommitResultIsFailed(r);
            ignored = r && daveCommitResultIsIgnored(r);
            if (r)
                daveCommitResultDestroy(r);
        } else {
            const char *ids[MAX_USERS + 1];
            size_t n_ids = recognized(c, ids);
            DAVEWelcomeResultHandle r = daveSessionProcessWelcome(c->dave, b.payload + 2, b.len - 2, ids, n_ids);
            failed = !r;
            if (r)
                daveWelcomeResultDestroy(r);
        }
        pthread_mutex_unlock(&mlock);
        LOG("stream: DAVE %s %s", b.op == 29 ? "commit" : "welcome", failed ? "failed" : "ok");
        if (failed) {
            if (c->readds < 3) {
                c->readds++;
                send_plain(c, voice_json_transition(31, tid));
            } else
                LOG("stream: DAVE keeps failing, no more re-adds (nothing is sent until a group forms)");
            return;
        }
        // As voice.c: an ignored commit is still acknowledged; only the re-add budget is kept.
        const int readds = c->readds;
        if (tid)
            send_plain(c, voice_json_transition(23, tid));
        dave_ready(c);
        if (ignored)
            c->readds = readds;
    }
}

static int on_text(conn *c, const char *json)
{
    cJSON *m = cJSON_Parse(json);
    if (!m)
        return 0;
    if (cJSON_IsNumber(cJSON_GetObjectItem(m, "seq")))
        c->seq_ack = num(m, "seq");
    int code = (int)num(m, "op");
    cJSON *d = cJSON_GetObjectItem(m, "d");
    int r = 0;
    switch (code) {
    case 8: // HELLO
        c->hb_ms = num(d, "heartbeat_interval");
        if (c->hb_ms < 1000)
            c->hb_ms = 1000;
        c->next_hb = mono_ms() + c->hb_ms;
        break;
    case 2:
        r = on_ready(c, d);
        break;
    case 4:
        r = on_session(c, d);
        break;
    case 14: // SESSION_UPDATE: encoder cannot switch codecs during a run
        r = check_video_codec(c, d, 14);
        break;
    case 6:
        c->hb_acked = 1;
        break;
    case 11: {
        cJSON *u;
        cJSON_ArrayForEach(u, cJSON_GetObjectItem(d, "user_ids"))
            if (cJSON_IsString(u))
                users_add(c, u->valuestring);
        break;
    }
    case 13:
        if (str(d, "user_id"))
            users_remove(c, str(d, "user_id"));
        break;
    case 21: { // PREPARE_TRANSITION
        int64_t tid = num(d, "transition_id");
        c->pending_version = (int)num(d, "protocol_version");
        if (tid == 0) {
            pthread_mutex_lock(&mlock);
            c->dave_version = c->pending_version;
            update_media(c);
            pthread_mutex_unlock(&mlock);
        } else
            r = send_plain(c, voice_json_transition(23, tid));
        break;
    }
    case 22: // EXECUTE_TRANSITION
        pthread_mutex_lock(&mlock);
        c->dave_version = c->pending_version;
        update_media(c);
        pthread_mutex_unlock(&mlock);
        break;
    case 24: // PREPARE_EPOCH; epoch 1 starts a new group
        if (num(d, "epoch") == 1) {
            pthread_mutex_lock(&mlock);
            if (c->dave)
                daveSessionDestroy(c->dave);
            c->dave = NULL;
            c->dave_ready = 0;
            c->readds = 0; // a new epoch gets its own re-add budget
            dave_start(c, (int)num(d, "protocol_version"));
            update_media(c);
            pthread_mutex_unlock(&mlock);
            r = send_key_package(c);
        }
        break;
    default: { // once per opcode, without logging the server's payload
        static uint64_t seen;
        if (code >= 0 && code < 64 && !(seen >> code & 1)) {
            seen |= 1ull << code;
            LOG("stream: op %d not handled (%zu bytes)", code, strlen(json));
        }
    }
    }
    cJSON_Delete(m);
    return r;
}

// A connection of an older generation (Go Live stopped and started again) is not wanted:
// it must make way for the new one, which waits for it (connect_locked).
static int still_wanted(const conn *c)
{
    pthread_mutex_lock(&lock);
    int w = want && c->gen == gen;
    pthread_mutex_unlock(&lock);
    return w && voice_wanted();
}

// The websocket's life. Returns the close code, 0 when stopped, -1 dropped, -2 fatal.
static int serve(conn *c)
{
    if (identify(c) != 0)
        return -1;
    c->hb_acked = 1;
    int64_t next_key = 0, next_log = mono_ms() + 5000, last_asked = 0;
    for (;;) {
        if (!still_wanted(c))
            return 0;
        if (c->spent) {
            snprintf(c->err, sizeof c->err, "Go Live ran for too long in one go. Start it again.");
            return -2;
        }
        int64_t now = mono_ms();
        if (c->next_hb && now >= c->next_hb) {
            if (!c->hb_acked)
                return -1;
            c->hb_sent = now;
            c->hb_acked = 0;
            if (send_plain(c, voice_json_heartbeat(now, c->seq_ack)) != 0)
                return -1;
            c->next_hb = now + c->hb_ms;
        }
        // A viewer who lost the picture asks (PLI/FIR); otherwise one every KEY_EVERY_MS for late
        // joiners. Each keyframe is several times a normal frame, so not every second any more.
        const int asked = read_rtcp(c);
        if (c->media_ok && (now >= next_key || (asked && now - last_asked >= 500))) {
            bc_request_keyframe();
            next_key = now + KEY_EVERY_MS;
            if (asked)
                last_asked = now;
        }
        if (now >= next_log) {
            pthread_mutex_lock(&mlock);
            LOG("stream: sent %u frames, %u audio, %u packets, %u dropped; media %d, DAVE %d ready %d, %d users; "
                "video %llu kbit/s",
                c->sent_frames, c->sent_audio, c->sent_packets, c->dropped, c->media_ok, c->dave_version,
                c->dave_ready, c->n_users, (unsigned long long)(c->video_bytes * 8 / 1000 / 5));
            c->video_bytes = 0;
            pthread_mutex_unlock(&mlock);
            pthread_mutex_lock(&mlock); // on_video writes these
            if (c->sent_frames)
                LOG("stream: frame gaps vs period (5 s) in <.5 %u <.9 %u ~1 %u <1.5 %u <2.5 %u more %u; "
                    "stamped <.5 %u <.9 %u ~1 %u <1.5 %u <2.5 %u more %u; longest send %lld us",
                    c->in_gaps[0], c->in_gaps[1], c->in_gaps[2], c->in_gaps[3], c->in_gaps[4], c->in_gaps[5],
                    c->ts_gaps[0], c->ts_gaps[1], c->ts_gaps[2], c->ts_gaps[3], c->ts_gaps[4], c->ts_gaps[5],
                    (long long)c->longest_send_us);
            memset(c->in_gaps, 0, sizeof c->in_gaps);
            memset(c->ts_gaps, 0, sizeof c->ts_gaps);
            c->longest_send_us = 0;
            pthread_mutex_unlock(&mlock);
            const rtcp_stats *r = &c->rtcp_v;
            if (c->rtcp_in) // jitter: 90 kHz video clock
                LOG("stream: viewers report (5 s, %u RTCP, %u unreadable): %u reports, lost up to %u%%, total %d, "
                    "jitter up to %u ms, %u packets asked again, %u RTX, %u ring misses, "
                    "%u PLI, %u FIR, estimate %u kbit/s",
                    c->rtcp_in, c->rtcp_bad, r->reports, r->max_fraction * 100 / 256, (int)r->cumulative,
                    (unsigned)(r->max_jitter / 90), r->nack_packets, c->rtx_sent, c->rtx_missed,
                    r->pli, r->fir, (unsigned)(r->remb_bps / 1000));
            const int32_t total = r->cumulative; // a running total: kept across windows
            memset(&c->rtcp_v, 0, sizeof c->rtcp_v);
            c->rtcp_v.cumulative = total;
            c->rtcp_in = c->rtcp_bad = 0;
            c->rtx_sent = c->rtx_missed = 0;
            next_log = now + 5000;
        }
        int m = ws_recv(&c->ws, 200);
        if (m == 0)
            continue;
        if (m == WS_CLOSE)
            return c->ws.close_code;
        if (m < 0)
            return -1;
        if (m == WS_BINARY) {
            on_binary(c, c->ws.msg, c->ws.msg_len);
            continue;
        }
        int r = on_text(c, (const char *)c->ws.msg);
        if (r)
            return r;
    }
}

static void connect_locked(void);

static int stream_cancelled(void *ctx)
{
    return !still_wanted((const conn *)ctx);
}

static void *stream_main(void *arg)
{
    conn *c = arg;
    pthread_t video_thread;
    int video_started = 0;
    if (!bc_paced()) {
        pthread_mutex_lock(&video_lock);
        video_id = video_seq = video_loss_seq = 0;
        video_head = video_count = video_dropped = 0;
        video_active = 1;
        if (pthread_create(&video_thread, NULL, video_main, NULL) == 0)
            video_started = 1;
        else
            video_active = 0;
        pthread_mutex_unlock(&video_lock);
    }
    char url[400];
    snprintf(url, sizeof url, "wss://%s/?v=8", c->endpoint);
    int code = -1;
    if (!bc_paced() && !video_started) {
        code = fatal(c, "Could not start the video sender.");
    } else if (ws_open_cancel(&c->ws, url, stream_cancelled, c) == 0) {
        code = serve(c);
        if (c->announced) {
            send_plain(c, voice_json_speaking(0, c->audio_ssrc));
            video_attributes(c, 0);
        }
        ws_close(&c->ws, 1000);
    } else
        tls_close(&c->ws.tls);
    pthread_mutex_lock(&mlock);
    if (media == c) {
        media = NULL;
        media_id = 0;
    }
    pthread_mutex_unlock(&mlock);
    if (video_started)
        c->dropped += video_stop(video_thread);
    LOG("stream: connection ended (%d): %u frames, %u audio, %u packets", code, c->sent_frames, c->sent_audio,
        c->sent_packets);
    const char *why = code == -2 ? c->err
                      : code == 4017 ? "Discord asked for end-to-end encryption the stream did not set up."
                      : code != 0    ? "Lost Discord's stream server."
                                     : NULL;
    pthread_mutex_lock(&lock);
    const int current = c->gen == gen;
    if (current) {
        if (want) { // ended by itself: take the stream down at Discord too
            cJSON *d = cJSON_CreateObject();
            cJSON_AddStringToObject(d, "stream_key", key_);
            gw_push(19, d);
            want = 0;
        }
        rtc_server[0] = endpoint[0] = token[0] = 0;
        set_state_locked(why ? "error" : "off", why ? why : "");
        bc_stop(); // the picture has nowhere to go
    }
    running = 0;
    if (!current)
        connect_locked(); // the newer stream's details may have come while this one ended
    if (!running)
        pthread_cond_broadcast(&stopped_cond);
    pthread_mutex_unlock(&lock);
    if (c->enc)
        daveEncryptorDestroy(c->enc);
    if (c->dave)
        daveSessionDestroy(c->dave);
    if (c->udp >= 0)
        close(c->udp);
    free(c);
    return NULL;
}

// lock held. Both halves of the server's answer are in: open the connection.
static void connect_locked(void)
{
    if (running || !want || !rtc_server[0] || !endpoint[0] || !token[0])
        return;
    conn *c = calloc(1, sizeof *c);
    if (!c)
        return;
    c->gen = gen;
    c->video_h265 = bc_video_h265();
    c->video_pt = c->video_h265 ? PT_H265 : PT_H264;
    c->video_rtx_pt = c->video_h265 ? PT_H265_RTX : PT_H264_RTX;
    c->udp = -1;
    c->seq_ack = -1;
    copy(c->endpoint, sizeof c->endpoint, endpoint);
    copy(c->token, sizeof c->token, token);
    copy(c->server_id, sizeof c->server_id, rtc_server);
    copy(c->user_id, sizeof c->user_id, self);
    copy(c->session_id, sizeof c->session_id, session);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 512 * 1024);
    pthread_t th;
    if (pthread_create(&th, &attr, stream_main, c) == 0)
        running = 1;
    else
        free(c);
}

// lock held. Copy the new key for logging after unlock.
static int stream_start_locked(char *asked_key)
{
    char g[IDS], ch[IDS], me[IDS], sess[64];
    if (!voice_current(g, ch, me, sess)) {
        set_state_locked("error", "Join a call first.");
        return -1;
    }
    if (want)
        return 0;
    want = 1;
    gen++;
    created = 0;
    viewers = 0;
    rtc_server[0] = endpoint[0] = token[0] = 0; // the last stream's, if its connection still ends
    copy(guild, sizeof guild, g);
    copy(channel, sizeof channel, ch);
    copy(self, sizeof self, me);
    copy(session, sizeof session, sess);
    if (g[0])
        snprintf(key_, sizeof key_, "guild:%s:%s:%s", g, ch, me);
    else
        snprintf(key_, sizeof key_, "call:%s:%s", ch, me);
    cJSON *d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "type", g[0] ? "guild" : "call");
    cJSON_AddItemToObject(d, "guild_id", g[0] ? cJSON_CreateString(g) : cJSON_CreateNull());
    cJSON_AddStringToObject(d, "channel_id", ch);
    cJSON_AddNullToObject(d, "preferred_region");
    gw_push(18, d);
    d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "stream_key", key_);
    cJSON_AddFalseToObject(d, "paused");
    gw_push(22, d);
    set_state_locked("starting", "");
    copy(asked_key, sizeof key_, key_);
    return 0;
}

int stream_start(void)
{
    char asked_key[sizeof key_] = "";
    pthread_mutex_lock(&lock);
    int rc = stream_start_locked(asked_key);
    pthread_mutex_unlock(&lock);
    if (asked_key[0])
        LOG("stream: asked for %s", asked_key);
    return rc;
}

// lock held.
static void stream_stop_locked(void)
{
    if (want) {
        cJSON *d = cJSON_CreateObject();
        cJSON_AddStringToObject(d, "stream_key", key_);
        gw_push(19, d);
    }
    want = 0;
    if (!running)
        set_state_locked("off", "");
}

void stream_stop(void)
{
    pthread_mutex_lock(&lock);
    stream_stop_locked();
    pthread_mutex_unlock(&lock);
}

int stream_wait_stopped(int timeout_ms)
{
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += timeout_ms / 1000;
    until.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (until.tv_nsec >= 1000000000L) {
        until.tv_sec++;
        until.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&lock);
    while (running) {
        if (pthread_cond_timedwait(&stopped_cond, &lock, &until) != 0)
            break;
    }
    int done = !running;
    pthread_mutex_unlock(&lock);
    return done ? 0 : -1;
}

void stream_on_dispatch(const char *type, cJSON *d)
{
    const char *k = str(d, "stream_key");
    pthread_mutex_lock(&lock);
    if (!want || !k || strcmp(k, key_) != 0) {
        pthread_mutex_unlock(&lock);
        return;
    }
    if (strcmp(type, "STREAM_CREATE") == 0) {
        created = 1;
        copy(rtc_server, sizeof rtc_server, str(d, "rtc_server_id"));
        connect_locked();
    } else if (strcmp(type, "STREAM_SERVER_UPDATE") == 0) {
        copy(endpoint, sizeof endpoint, str(d, "endpoint"));
        copy(token, sizeof token, str(d, "token"));
        connect_locked();
    } else if (strcmp(type, "STREAM_UPDATE") == 0) {
        viewers = cJSON_GetArraySize(cJSON_GetObjectItem(d, "viewer_ids"));
        LOG("stream: %d watching", viewers);
    } else if (strcmp(type, "STREAM_DELETE") == 0 && !created) {
        LOG("stream: the previous stream's end, ignored");
    } else if (strcmp(type, "STREAM_DELETE") == 0 && !cJSON_IsTrue(cJSON_GetObjectItem(d, "unavailable"))) {
        LOG("stream: Discord ended the stream (%s)", str(d, "reason") ? str(d, "reason") : "?");
        gw_cancel_unsent_start_locked();
        want = 0;
        if (!running) { // no connection to end it: say so here, and stop the picture
            set_state_locked("off", "");
            bc_stop();
        }
    }
    pthread_mutex_unlock(&lock);
}

int stream_golive(int on, const char **why)
{
    if (!on) {
        pthread_mutex_lock(&lock);
        stream_stop_locked();
        bc_stop();
        pthread_mutex_unlock(&lock);
        return 0;
    }
    char asked_key[sizeof key_] = "";
    pthread_mutex_lock(&lock);
    if (stream_start_locked(asked_key) != 0) {
        pthread_mutex_unlock(&lock);
        if (why)
            *why = stream_error();
        return -1;
    }
    // bc_start does not call stream APIs synchronously; its worker may call stream_stop
    // after this lock is released. Serialize capture startup with stop and teardown.
    if (bc_start() != 0) {
        stream_stop_locked();
        set_state_locked("off", "");
        pthread_mutex_unlock(&lock);
        if (why)
            *why = bc_error();
        return -1;
    }
    pthread_mutex_unlock(&lock);
    if (asked_key[0])
        LOG("stream: asked for %s", asked_key);
    return 0;
}
