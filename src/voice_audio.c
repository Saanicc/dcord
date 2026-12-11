// SPDX-License-Identifier: AGPL-3.0-or-later
#include "voice_audio.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "audio_limiter.h"
#include "mic_agc.h"
#include "headset_volume.h"
#include "core_key.h"
#include "log.h"
#include "pcm_stream.h"
#include "pcm_clients.h"
#include "voice_relay.h"
#include "mic_owner.h"
#include "console_user.h"
#include "overlay.h"
#include "controller_voice.h"
#include "notify.h"
#ifdef __PROSPERO__
#include "broadcast.h"
#endif
#include "prefs.h"
#include "voice_proto.h"
#include "voice.h"

#ifdef __PROSPERO__
int32_t sceShellCoreUtilGetUmmStatus(int32_t user, void *out8);
int32_t sceShellCoreUtilSwitchMicMute(int32_t userId, int32_t mode);
#endif

#define RMS_THRESHOLD 150 // speech frame RMS (DualSense mic: ~20-50 in quiet, hundreds+ in speech)
#define HANG_FRAMES 40    // 800 ms after the last speech frame: no drop-outs between words
#define MIC_LAG_FRAMES 4  // more mic than this waiting (80 ms): drop the oldest, keep latency low
#define MIC_GAP_MS 100    // no mic data this long while speaking: fill with silence
#define MAX_PEERS 99 // speakers we decode at once; matches the 99 users voice.c tracks
#define MIC_CAP (VAU_RATE / 2) // half a second of mic; older samples go
#define OUT_CAP 8              // playback frames queued for the app (160 ms)
#define OUT_FRAME_BYTES (4 * VAU_FRAME) // one stereo 20 ms frame as bytes
#define SPEAK_MS 300
#define KEEPALIVE_MS 5000
#define REQ_CAP 8
#define RELAY_GRACE_MS 90000
#define TICK_MS 20
#define KEY_GRACE_MS 3000
#define KEY_MISSING_MS 1000
#define KEY_MISSING_PACKETS 50
#define KEY_RECOVERIES 3

// ---- pure pieces ---------------------------------------------------------------

OpusEncoder *vau_encoder_new(void)
{
    int err = OPUS_OK;
    OpusEncoder *e = opus_encoder_create(VAU_RATE, 1, OPUS_APPLICATION_VOIP, &err);
    if (!e || err != OPUS_OK) {
        if (e)
            opus_encoder_destroy(e);
        return NULL;
    }
    opus_encoder_ctl(e, OPUS_SET_BITRATE(64000));
    return e;
}

OpusDecoder *vau_decoder_new(void)
{
    int err = OPUS_OK;
    OpusDecoder *d = opus_decoder_create(VAU_RATE, 2, &err);
    if (!d || err != OPUS_OK) {
        if (d)
            opus_decoder_destroy(d);
        return NULL;
    }
    return d;
}

int vau_vad_frame(vau_vad *v, const int16_t *mono, int n)
{
    int64_t e = 0;
    for (int i = 0; i < n; i++)
        e += (int64_t)mono[i] * mono[i];
    const double threshold = v->threshold > 0 ? v->threshold : RMS_THRESHOLD;
    if (n > 0 && e / n > threshold * threshold)
        v->hang = HANG_FRAMES;
    else if (v->hang > 0)
        v->hang--;
    return v->hang > 0;
}

void vau_rtp_header(uint8_t out[12], uint16_t seq, uint32_t ts, uint32_t ssrc)
{
    out[0] = 0x80;
    out[1] = VAU_RTP_PT;
    out[2] = seq >> 8;
    out[3] = (uint8_t)seq;
    out[4] = ts >> 24;
    out[5] = ts >> 16;
    out[6] = ts >> 8;
    out[7] = (uint8_t)ts;
    out[8] = ssrc >> 24;
    out[9] = ssrc >> 16;
    out[10] = ssrc >> 8;
    out[11] = (uint8_t)ssrc;
}

int vau_rtp_parse(const uint8_t *p, size_t n, vau_rtp *r)
{
    if (n < 12 || (p[0] >> 6) != 2 || (p[1] & 0x7f) != VAU_RTP_PT)
        return -1;
    size_t off = 12 + 4 * (size_t)(p[0] & 0x0f);
    if (p[0] & 0x10) { // extension: profile, length in 32-bit words, then the words
        if (n < off + 4)
            return -1;
        off += 4 + 4 * (size_t)(p[off + 2] << 8 | p[off + 3]);
    }
    size_t end = n;
    if (p[0] & 0x20) { // padding: the last octet counts the padding, itself included
        size_t pad = p[n - 1];
        if (pad == 0 || pad > n)
            return -1;
        end = n - pad;
    }
    if (off > end)
        return -1;
    r->seq = (uint16_t)(p[2] << 8 | p[3]);
    r->ts = (uint32_t)p[4] << 24 | (uint32_t)p[5] << 16 | (uint32_t)p[6] << 8 | p[7];
    r->ssrc = (uint32_t)p[8] << 24 | (uint32_t)p[9] << 16 | (uint32_t)p[10] << 8 | p[11];
    r->off = off;
    r->len = end - off;
    return 0;
}

// Discord's silence frame: sent and received as it is, never DAVE-encrypted (discord.js).
static int is_silence(const uint8_t *p, size_t n)
{
    return n == 3 && p[0] == 0xf8 && p[1] == 0xff && p[2] == 0xfe;
}

size_t vau_build_packet(DAVEEncryptorHandle enc, const uint8_t key[32], uint32_t ssrc, uint16_t seq,
                        uint32_t ts, uint32_t counter, const uint8_t *opus, size_t n, uint8_t *out, size_t cap)
{
    uint8_t body[VAU_MAX_PKT], plain[VAU_MAX_PKT];
    const uint8_t *payload = opus;
    size_t m = n;
    if (enc && !is_silence(opus, n)) {
        size_t room = daveEncryptorGetMaxCiphertextByteSize(enc, DAVE_MEDIA_TYPE_AUDIO, n);
        if (room > sizeof body || daveEncryptorEncrypt(enc, DAVE_MEDIA_TYPE_AUDIO, ssrc, opus, n, body, room,
                                                       &m) != DAVE_ENCRYPTOR_RESULT_CODE_SUCCESS)
            return 0;
        payload = body;
    }
    if (12 + m > sizeof plain)
        return 0;
    vau_rtp_header(plain, seq, ts, ssrc);
    memcpy(plain + 12, payload, m);
    return voice_gcm_seal(key, counter, plain, 12 + m, out, cap);
}

size_t vau_open_packet(DAVEDecryptorHandle dec, const uint8_t key[32], const uint8_t *pkt, size_t n,
                       uint8_t *out, size_t cap, uint32_t *ssrc)
{
    uint8_t plain[VAU_MAX_PKT];
    if (n < 2 || (pkt[1] & 0x7f) != VAU_RTP_PT || n > VAU_MAX_PKT)
        return 0;
    size_t pn = voice_gcm_open(key, pkt, n, plain, sizeof plain);
    vau_rtp r;
    if (!pn || vau_rtp_parse(plain, pn, &r) != 0 || r.len == 0 || r.len > cap)
        return 0;
    if (ssrc)
        *ssrc = r.ssrc;
    const uint8_t *payload = plain + r.off;
    if (!dec || is_silence(payload, r.len)) {
        memcpy(out, payload, r.len);
        return r.len;
    }
    size_t got = 0;
    if (daveDecryptorDecrypt(dec, DAVE_MEDIA_TYPE_AUDIO, payload, r.len, out, cap, &got) !=
        DAVE_DECRYPTOR_RESULT_CODE_SUCCESS)
        return 0;
    return got;
}

void vau_fifo_push(vau_fifo *f, const int16_t *stereo)
{
    if (f->count == VAU_FIFO) { // full: the oldest frame goes
        f->head = (f->head + 1) % VAU_FIFO;
        f->count--;
    }
    memcpy(f->pcm[(f->head + f->count) % VAU_FIFO], stereo, sizeof f->pcm[0]);
    f->count++;
}

int vau_fifo_pop(vau_fifo *f, int16_t *stereo)
{
    if (!f->primed) {
        if (f->count < 2)
            return 0;
        f->primed = 1;
    }
    if (f->count == 0) { // ran dry: wait for two frames again
        f->primed = 0;
        return 0;
    }
    memcpy(stereo, f->pcm[f->head], sizeof f->pcm[0]);
    f->head = (f->head + 1) % VAU_FIFO;
    f->count--;
    return 1;
}

void vau_mix_add(int32_t *acc, const int16_t *stereo)
{
    for (int i = 0; i < 2 * VAU_FRAME; i++)
        acc[i] += stereo[i];
}

static audio_limiter voice_limiter;

void vau_mix_out(const int32_t *acc, int16_t *stereo)
{
    float pcm[2 * VAU_FRAME];
    for (int i = 0; i < 2 * VAU_FRAME; i++)
        pcm[i] = acc[i] / 32768.0f;
    audio_limit(&voice_limiter, pcm, VAU_FRAME, 2, VAU_RATE);
    for (int i = 0; i < 2 * VAU_FRAME; i++)
        stereo[i] = (int16_t)(pcm[i] * 32768.0f);
}

int vau_loopback(uint32_t addr_be)
{
    return (ntohl(addr_be) >> 24) == 127;
}

// ---- engine ---------------------------------------------------------------------

typedef struct {
    int used, keyed;
    char user[VAU_ID];
    uint32_t ssrc;
    int64_t heard_ms;
    int64_t missing_since, missing_last;
    unsigned missing_packets;
    uint32_t missing_ssrc;
    OpusDecoder *dec;
    DAVEDecryptorHandle dave;
    vau_fifo fifo;
} peer;

typedef struct {
    int speaking;
    uint32_t ssrc;
    uint64_t ticket;
} speak_req;

// Everything below is guarded by mu. The voice thread and the engine both touch libdave.
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static OpusEncoder *enc_opus;
static int listen_fd = -1, usb_listen_fd = -1, relay_listen_fd = -1;
static pcm_clients audio_clients = PCM_CLIENTS_INIT;
#ifdef SO_NOSIGPIPE
#define RELAY_SEND_FLAGS MSG_DONTWAIT
#else
#define RELAY_SEND_FLAGS (MSG_DONTWAIT | MSG_NOSIGNAL)
#endif
// Framed transport stays outside raw PCM byte alignment.
static pcm_client relay_client = PCM_CLIENT_INIT;
// Engine mutex held. Call intent survives voice reconnects; reset only after leaving.
static unsigned relay_call_active;
static int relay_call_notified, relay_output_fallback;
static int64_t relay_call_deadline, relay_next_check;

static voice_relay_parser relay_parser, relay_sent_parser;
static unsigned relay_status_flags;
static mic_owner console_mic;
static int console_mic_identity_known;
static int32_t console_mic_user = -1;
static uint32_t console_mic_identity_generation;
static int app_control = -1;
static uint32_t relay_generation, relay_identity_generation;
static int32_t relay_identity_user = -1;
static int app_framed;
static voice_relay_parser app_parser, app_sent_parser;
static uint8_t app_tx[32768];
static size_t app_tx_len;
static uint32_t app_generation, app_identity_generation;
static int32_t app_identity_user = -1;
static int64_t app_level_next_ms;
static int relay_control = -1, relay_discarding;
static uint8_t relay_tx[32768];
static size_t relay_tx_len;
static uint64_t relay_play_bytes, relay_mic_bytes;
static int64_t relay_log_ms;
static struct {
    unsigned seq, activation;
    int input, pending, completing;
    uint64_t preference_token;
    int64_t deadline;
    const char *result;
} relay_pick;

static _Atomic int usb_client, app_client;
static _Atomic int usb_paused, remote_play_reserved;

// the connection (set by vau_attach / vau_dave_state)
static int attached, udp = -1;
// The socket failed for good (the console aborts a process's sockets when the network goes
// down): the voice thread connects afresh, which brings a new one.
static _Atomic int udp_dead;

static void udp_error(const char *what)
{
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR || errno == ENOBUFS)
        return; // full or interrupted: the next one may go
    if (!udp_dead)
        LOG("voice audio: UDP %s failed (%d), the voice connection starts afresh", what, errno);
    udp_dead = 1;
}

int vau_udp_dead(void)
{
    return udp_dead;
}
static uint8_t key[32];
static uint32_t my_ssrc;
static char self_id[VAU_ID];
static DAVESessionHandle session;
static int dave_version, dave_ready, dave_dirty;
static DAVEEncryptorHandle encryptor;
static unsigned dave_epoch, key_recoveries;
static int64_t key_epoch_ms, key_retry_ms;
static int key_recovery_peer = -1; // mu: consumed by the voice thread, never called from peer_key
static int mute = 1, deaf = 0, system_mute;
static int mic_wanted;
static peer peers[MAX_PEERS];

// our stream: counters never reset, so a key is never reused with a nonce
static uint16_t seq;
static uint32_t ts, counter, ka_counter;
static int64_t last_ka_ms, last_self_ms;
static int64_t rtp_next_ms;
static vau_vad vad;
static int vad_on, audio_ok; // audio_ok: the voice thread sent our SPEAKING start
static speak_req reqs[REQ_CAP];
static int req_head, req_count;
static uint64_t req_ticket, start_ticket;
static int wake_pipe[2] = {-1, -1}; // process lifetime: never closed under a waiting poll
static pthread_once_t wake_once = PTHREAD_ONCE_INIT;

// Booskazed's diagnosis in issue #9: gating on SPEAKING dropped the speech onset.
// Keep PCM, not Opus: pre-roll and pending frames must enter the encoder in order.
static int16_t pre_roll[VAU_PREROLL_FRAMES][VAU_FRAME];
static int pre_head, pre_count;
static int16_t pending_pcm[VAU_PENDING_FRAMES][VAU_FRAME];
static int pending_head, pending_count, onset_abandoned;
static int64_t speech_trip_ms, speaking_sent_ms;
static int onset_log;

// the mic (bytes from the app, 16-bit little endian mono) and playback (stereo, same format)
static int16_t mic[MIC_CAP];
static int64_t mic_last_ms; // when mic data last arrived from the app
// Counters for the 5-second stats line while in a call (where audio stops, at a glance).
static unsigned st_rx, st_nopeer, st_nokey, st_open_fail, st_decoded, st_mixed, st_out_bytes, st_mic_bytes,
    st_sent, st_seal_fail;
static int64_t st_at;
static struct {
    double rms_sum, rms_max;
    unsigned frames, open, peak, clipped;
    int gain;
    float threshold, agc_db;
    const char *source;
} st_mic;
static mic_agc agc;           // automatic level of the outgoing mic, per input source
static int agc_owner = -1;

static int mic_head, mic_count, mic_carry = -1, mic_skip;
static uint8_t out_buf[OUT_CAP * OUT_FRAME_BYTES];
static size_t out_len;
static headset_volume controller_volume;

// The external device (vau_ext_*). Its thread must never wait on the engine, which
// holds mu through Opus and DAVE, so the two meet only in these rings under ext_mu.
static pthread_mutex_t ext_mu = PTHREAD_MUTEX_INITIALIZER;
static unsigned ext_available; // mu: owners remain available while USB overrides them
static unsigned ext_no_mic; // mu: playback-only or failed external inputs
static unsigned ext_no_speaker; // mu: capture-only external devices
enum { ROUTE_APP = 0, ROUTE_CONTROLLER = 8 }; // External owner classes keep their existing values.
static _Atomic int output_owner, input_owner; // effective output/input, changed under mu then ext_mu
static int speaker_choice, microphone_choice, speaker_fallback, microphone_fallback;
static int output_fd = -1, input_fd = -1;
static int16_t ext_mic[MIC_CAP];
static int ext_mic_head, ext_mic_count;
static ds5_pcm_stream ext_out; // playback with a 60 ms prefill (tools/ds5-usb-bridge)

static int64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void wake_init(void)
{
    int fds[2];
    if (pipe(fds) != 0)
        return;
    for (int i = 0; i < 2; i++) {
        int flags = fcntl(fds[i], F_GETFL, 0);
        if (flags < 0 || fcntl(fds[i], F_SETFL, flags | O_NONBLOCK) < 0 ||
            fcntl(fds[i], F_SETFD, FD_CLOEXEC) < 0) {
            close(fds[0]);
            close(fds[1]);
            return;
        }
    }
    wake_pipe[0] = fds[0];
    wake_pipe[1] = fds[1];
}

int vau_speaking_fd(void)
{
    pthread_once(&wake_once, wake_init);
    return wake_pipe[0];
}

void vau_speaking_drain(void)
{
    int fd = vau_speaking_fd();
    char bytes[64];
    ssize_t n;
    if (fd >= 0)
        do {
            n = read(fd, bytes, sizeof bytes);
        } while (n > 0 || (n < 0 && errno == EINTR));
}

static void req_push(int speaking)
{
    speak_req r = {speaking, my_ssrc, ++req_ticket};
    if (speaking)
        start_ticket = r.ticket;
    if (req_count == REQ_CAP) { // the voice thread is stuck: the newest replaces the last
        reqs[(req_head + req_count - 1) % REQ_CAP] = r;
    } else {
        reqs[(req_head + req_count) % REQ_CAP] = r;
        req_count++;
    }
    if (vau_speaking_fd() >= 0) {
        ssize_t n;
        do {
            n = write(wake_pipe[1], "s", 1);
        } while (n < 0 && errno == EINTR);
        // EAGAIN means a wake is already pending; never block the audio engine.
    }
}

static void peer_free(peer *p)
{
    if (key_recovery_peer == p - peers)
        key_recovery_peer = -1;
    if (p->dave)
        daveDecryptorDestroy(p->dave);
    if (p->dec)
        opus_decoder_destroy(p->dec);
    memset(p, 0, sizeof *p);
}

static void peers_clear(void)
{
    for (int i = 0; i < MAX_PEERS; i++)
        peer_free(&peers[i]);
}

// Lock held. Gives the decryptor the sender's current ratchet (a copy: ours to destroy).
static void peer_key(peer *p)
{
    if (!p->dave)
        p->dave = daveDecryptorCreate();
    DAVEKeyRatchetHandle r = session && dave_version > 0 ? daveSessionGetKeyRatchet(session, p->user) : NULL;
    if (p->dave && r) {
        daveDecryptorTransitionToKeyRatchet(p->dave, r);
        p->keyed = 1;
        if (p->missing_packets) {
            key_recoveries = 0;
            if (key_recovery_peer == p - peers)
                key_recovery_peer = -1;
        }
        p->missing_since = p->missing_last = 0;
        p->missing_packets = 0;
    }
    if (r)
        daveKeyRatchetDestroy(r);
}

// Lock held. Only authenticated, non-silence RTP can establish sustained missing audio.
// An unknown SSRC is evidence for the still-unmapped candidates, not an identity mapping.
static void missing_audio(peer *known, uint32_t ssrc, const uint8_t *pkt, size_t n)
{
    int64_t now = now_ms();
    if (!session || dave_version <= 0 || !dave_ready || now - key_epoch_ms < KEY_GRACE_MS)
        return;
    uint8_t plain[VAU_MAX_PKT];
    vau_rtp r;
    size_t m = voice_gcm_open(key, pkt, n, plain, sizeof plain);
    if (!m || vau_rtp_parse(plain, m, &r) || !r.len || is_silence(plain + r.off, r.len))
        return;
    for (int i = 0; i < MAX_PEERS; i++) {
        peer *p = &peers[i];
        if (!p->used || p->keyed || (known ? p != known : p->ssrc != 0))
            continue;
        if (!p->missing_packets || now - p->missing_last > KEY_MISSING_MS) {
            p->missing_since = now;
            p->missing_packets = 0;
        }
        p->missing_ssrc = ssrc;
        p->missing_last = now;
        if (p->missing_packets < KEY_MISSING_PACKETS)
            p->missing_packets++;
        if (p->missing_packets >= KEY_MISSING_PACKETS && now - p->missing_since >= KEY_MISSING_MS &&
            now >= key_retry_ms && key_recoveries < KEY_RECOVERIES && key_recovery_peer < 0)
            key_recovery_peer = i;
    }
}

// Voice thread only. Recheck a late key before consuming the flag; no voice calls under mu.
int vau_take_key_recovery(unsigned epoch, char user[VAU_ID], uint32_t *ssrc)
{
    pthread_mutex_lock(&mu);
    int i = key_recovery_peer, got = 0;
    key_recovery_peer = -1;
    if (attached && session && dave_version > 0 && dave_ready && dave_epoch == epoch && i >= 0) {
        peer *p = &peers[i];
        if (p->used && p->missing_packets && now_ms() - p->missing_last <= KEY_MISSING_MS) {
            peer_key(p);
            if (!p->keyed && key_recoveries < KEY_RECOVERIES && now_ms() >= key_retry_ms) {
                snprintf(user, VAU_ID, "%s", p->user);
                *ssrc = p->missing_ssrc;
                key_recoveries++;
                key_retry_ms = now_ms() + KEY_GRACE_MS;
                got = 1;
            }
        }
    }
    pthread_mutex_unlock(&mu);
    return got;
}

// Lock held. The epoch moved: our encryptor and every decryptor take the new ratchets.
static void refresh_keys(void)
{
    dave_dirty = 0;
    if (encryptor) {
        DAVEKeyRatchetHandle r = session && dave_version > 0 && dave_ready
                                     ? daveSessionGetKeyRatchet(session, self_id)
                                     : NULL;
        if (r) {
            daveEncryptorSetKeyRatchet(encryptor, r);
            daveKeyRatchetDestroy(r);
        }
    }
    for (int i = 0; i < MAX_PEERS; i++)
        if (peers[i].used && peers[i].dave) {
            peers[i].keyed = 0;
            peer_key(&peers[i]);
        }
}

static peer *peer_by_ssrc(uint32_t ssrc)
{
    for (int i = 0; i < MAX_PEERS; i++)
        if (peers[i].used && peers[i].ssrc == ssrc)
            return &peers[i];
    return NULL;
}

static void mic_push(const uint8_t *b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (mic_carry < 0) {
            mic_carry = b[i];
            continue;
        }
        mic_last_ms = now_ms();
        mic[(mic_head + mic_count) % MIC_CAP] = (int16_t)(uint16_t)(mic_carry | b[i] << 8);
        mic_carry = -1;
        if (mic_count < MIC_CAP)
            mic_count++;
        else
            mic_head = (mic_head + 1) % MIC_CAP;
    }
}

static void external_select(void);
static void mic_state_reset(void);

static void mic_wanted_update(void)
{
    int wanted = attached && !mute && !system_mute && !deaf;
    mic_wanted = wanted;
}

static void client_discard(pcm_client *socket)
{
    pcm_clients_discard(socket);
}

static pcm_client *route_client_dir(int owner, int input)
{
    return owner == ROUTE_APP ? (relay_client.fd >= 0 && (!input || !(relay_status_flags & 4))
                                ? &relay_client : &audio_clients.app)
           : owner == ROUTE_CONTROLLER ? &audio_clients.controller : NULL;
}

static pcm_client *route_client(int owner) { return route_client_dir(owner, 0); }

static void relay_pick_finish(int ok, const char *reason)
{
    if (!relay_pick.pending) return;
    if (ok && now_ms() >= relay_pick.deadline) { ok = 0; reason = "timeout"; }
    relay_pick.pending = 0;
    relay_pick.result = ok ? "ok" : "failed";
    relay_pick.completing = 1;
    LOG("voice relay: pick %u %s %s (%s)", relay_pick.seq,
        relay_pick.input ? "input" : "output", relay_pick.result, reason);
}

static void relay_drop(void)
{
    // No ACK/EOF path remains after any core-side disconnect.
    mic_owner_gone(&console_mic, MIC_RELAY);
    if (relay_client.fd >= 0) {
        if (relay_call_active) {
            relay_call_deadline = now_ms() + RELAY_GRACE_MS;
            relay_next_check = 0;
        }
        close(relay_client.fd);
        LOG("voice relay: disconnected");
    }
    relay_client = (pcm_client)PCM_CLIENT_INIT;
    relay_parser = (voice_relay_parser){0};
    relay_sent_parser = (voice_relay_parser){0};
    relay_status_flags = 0;
    relay_tx_len = 0;
    relay_control = -1;
    if (!relay_discarding) external_select();
}

static int relay_queue(uint8_t type, uint8_t flags, const void *payload, unsigned n)
{
    if (relay_client.fd < 0) return 0;
    if (n > VOICE_RELAY_MAX) { relay_drop(); return 0; }
    if (n + 4 > sizeof relay_tx - relay_tx_len)
        relay_tx_len = voice_relay_prune_playback(relay_tx, relay_tx_len, &relay_sent_parser);
    // A suspended peer must retain its socket for controls and eventual EOF.
    if (n + 4 > sizeof relay_tx - relay_tx_len) return 0;
    voice_relay_header(relay_tx + relay_tx_len, type, flags, n);
    if (n) memcpy(relay_tx + relay_tx_len + 4, payload, n);
    relay_tx_len += n + 4;
    return 1;
}

static int relay_sent(void *context, uint8_t type, uint8_t flags, const uint8_t *data, unsigned n)
{
    (void)context; (void)flags; (void)data;
    if (type == 'P') relay_play_bytes += n;
    else if (type == 'C') LOG("voice relay: C sent play=%d mic=%d", flags & 1, !!(flags & 2));
    return 1;
}

static void relay_flush(void)
{
    while (relay_client.fd >= 0 && relay_tx_len) {
        ssize_t n = send(relay_client.fd, relay_tx, relay_tx_len, RELAY_SEND_FLAGS);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        if (n <= 0) {
            relay_drop(); return;
        }
        voice_relay_feed(&relay_sent_parser, relay_tx, (size_t)n, relay_sent, NULL);
        memmove(relay_tx, relay_tx + n, relay_tx_len - (size_t)n);
        relay_tx_len -= (size_t)n;
    }
}

// Owner changes discard queued old playback. A frame already started on the wire
// must finish before a new C, otherwise the receiver would lose framing.
static void relay_output_reset(void)
{
    relay_tx_len = voice_relay_prune_playback(relay_tx, relay_tx_len, &relay_sent_parser);
    relay_control = -1;
}

static void console_mic_select(void)
{
    int32_t user;
    uint32_t identity;
    console_effective_snapshot(&user, &identity);
    if (console_mic_identity_known &&
        (user != console_mic_user || identity != console_mic_identity_generation)) {
        // Same producer, new user: its queued old M frames must precede a close ACK.
        // While waiting, neither those frames nor new capture can enter the encoder.
        mic_owner_select(&console_mic, MIC_NONE);
        if (input_owner == ROUTE_APP) {
            const int stop = vad_on || audio_ok || start_ticket || req_count;
            mic_state_reset();
            if (stop) req_push(0);
        }
    }
    console_mic_identity_known = 1;
    console_mic_user = user;
    console_mic_identity_generation = identity;
    unsigned target = mic_owner_pick(mic_wanted && input_owner == ROUTE_APP,
                                    audio_clients.app.fd >= 0 && app_framed,
                                    relay_client.fd >= 0 && !(relay_status_flags & 4));
    mic_owner_select(&console_mic, target);
}

// Pack the exact identity whose close/grant barrier console_mic_select established.
static void console_identity_control(uint8_t control[12], int32_t *user, uint32_t *generation)
{
    *user = console_mic_user;
    *generation = console_mic_identity_generation;
    mic_owner_pack(control, console_mic.generation);
    mic_owner_pack(control + 4, (uint32_t)*user);
    mic_owner_pack(control + 8, *generation);
}

static void relay_controls(void)
{
    console_mic_select();
    if (relay_client.fd < 0) return;
    int flags = (attached && !deaf && output_owner == ROUTE_APP && output_fd == relay_client.fd ? 1 : 0)
              | (attached && !mute && !system_mute && !deaf && input_owner == ROUTE_APP && input_fd == relay_client.fd && mic_owner_granted(&console_mic, MIC_RELAY) ? 2 : 0);
    uint8_t control[12]; int32_t user; uint32_t identity;
    console_identity_control(control, &user, &identity);
    if ((relay_control != flags || relay_generation != console_mic.generation ||
         relay_identity_user != user || relay_identity_generation != identity) &&
        relay_queue('C', (uint8_t)flags, control, sizeof control)) {
        relay_generation = console_mic.generation;
        relay_identity_user = user;
        relay_identity_generation = identity;
        relay_control = flags;
    }
}

static int relay_frame(void *context, uint8_t type, uint8_t flags, const uint8_t *data, unsigned n)
{
    (void)context;
    if (type == 'A') {
        if (n != 4) return 0;
        mic_owner_closed(&console_mic, MIC_RELAY, mic_owner_unpack(data));
    } else if (type == 'T') {
        if (n != 12) return 0;
        LOG("voice relay: underruns=%u primes=%u queue=%u frames/5s",
            mic_owner_unpack(data), mic_owner_unpack(data + 4), mic_owner_unpack(data + 8));
    } else if (type == 'S') {
        if (n) return 0;
        relay_status_flags = flags;
        LOG("voice relay: S out=%d in=%d mic_unavailable=%d", flags & 1, !!(flags & 2), !!(flags & 4));
    } else if (type == 'M') {
        if (n & 1) return 0;
        console_mic_select();
        relay_mic_bytes += n;
        if (!relay_discarding && mic_owner_granted(&console_mic, MIC_RELAY) && input_owner == ROUTE_APP && input_fd == relay_client.fd) {
            mic_push(data, n);
            st_mic_bytes += n;
        }
    }
    return 1;
}

static void relay_read(void)
{
    uint8_t bytes[4096];
    for (int i = 0; i < 16 && relay_client.fd >= 0; ++i) {
        ssize_t n = recv(relay_client.fd, bytes, sizeof bytes, MSG_DONTWAIT);
        if (n > 0) {
            if (!voice_relay_feed(&relay_parser, bytes, (size_t)n, relay_frame, NULL)) { relay_drop(); break; }
        } else if (n < 0 && errno == EINTR) continue;
        else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        else {
            relay_drop(); break;
        }
        if (i == 15 && relay_discarding) relay_drop();
    }
}

static int relay_headset_owner(void)
{
    unsigned playable = ext_available & ~ext_no_speaker;
    return (playable & VAU_EXT_USB) ? VAU_EXT_USB
           : (playable & VAU_EXT_BT) ? VAU_EXT_BT : 0;
}

// Voice lifecycle publishes intent while holding its own lock, then mu. A
// transport detach does not change intent: reconnects keep this call's fallback.
void vau_call_intent(unsigned call)
{
    pthread_mutex_lock(&mu);
    if (relay_call_active != call) {
        int was_fallback = relay_output_fallback;
        relay_call_active = call;
        relay_call_notified = relay_output_fallback = 0;
        relay_call_deadline = call ? now_ms() + RELAY_GRACE_MS : 0;
        relay_next_check = 0;
        if (was_fallback) external_select();
    }
    pthread_mutex_unlock(&mu);
}

static void relay_notice_tick(unsigned call, int64_t now, const char *state)
{
    // overlay_state() runs without mu and may outlive a leave or replacement.
    if (!call || call != relay_call_active) return;
    if (relay_client.fd >= 0) {
        if (relay_output_fallback) {
            relay_output_fallback = 0;
            external_select();
        }
        return;
    }
    int terminal = !strcmp(state, "failed") || !strcmp(state, "error") || !strcmp(state, "off");
    if (!terminal && now < relay_next_check) return;
    relay_next_check = now + 1000;
    // Re-evaluate missing playback even after a relay connected or a notice was
    // sent. Only notification delivery is suppressed for the rest of the call.
    if (!terminal && now < relay_call_deadline) return;
    int console_route = output_owner == ROUTE_APP || input_owner == ROUTE_APP;
    if (output_owner == ROUTE_APP || speaker_choice == 1 ||
        (!cv_usb_audio_enabled() && speaker_choice == 2))
        relay_output_fallback = 1;
    external_select();
    int switched = speaker_fallback &&
                   (speaker_choice == 1 || (!cv_usb_audio_enabled() && speaker_choice == 2)) &&
                   (output_owner == VAU_EXT_USB || output_owner == VAU_EXT_BT);
    if (relay_call_notified || (!console_route && !switched)) return;
    relay_call_notified = 1;
    // Only the mic may be on TV / Controller (output already a headset).
    notify_call_audio(switched ? "Overlay not loaded. Call audio switched to your headset."
                      : output_owner == ROUTE_APP ? "Overlay not loaded. Load it to hear calls in games."
                      : "Overlay not loaded. Load it to use the console mic in games.");
}

static void relay_tick(void)
{
    const int64_t now = now_ms();
    if (relay_pick.pending) {
        // ponytail: deadline only; "stopped" shows up between reload and launch and
        // when a slow worker passes the 20 s "starting" window, so it is no failure signal.
        if (now >= relay_pick.deadline) relay_pick_finish(0, "timeout");
    }
    relay_controls();
    relay_flush();
    if (relay_client.fd >= 0 && relay_control > 0 && now - relay_log_ms >= 5000) {
        LOG("voice relay: playback=%llu mic=%llu bytes/5s", (unsigned long long)relay_play_bytes,
            (unsigned long long)relay_mic_bytes);
        relay_play_bytes = relay_mic_bytes = 0;
        relay_log_ms = now;
    }
}

// mu and ext_mu held; only the selected input's state is reset.
static void client_buffers_reset(void)
{
    int stop = vad_on || audio_ok || start_ticket || req_count;
    mic_state_reset();
    mic_last_ms = 0;
    ext_mic_head = ext_mic_count = 0;
    if (stop)
        req_push(0);
}

// mu and ext_mu held; per-socket stereo alignment survives output switches.
static void external_buffers_reset(void)
{
    pcm_client *socket = route_client(output_owner);
    out_len = socket ? pcm_clients_playback_padding(socket) : 0;
    memset(out_buf, 0, out_len);
    memset(&ext_out, 0, sizeof ext_out);
    relay_output_reset();
    app_tx_len = voice_relay_prune_playback(app_tx, app_tx_len, &app_sent_parser);
    controller_volume = (headset_volume){0};
}

static void client_flags(void)
{
    usb_client = audio_clients.controller.fd >= 0;
    app_client = audio_clients.app.fd >= 0;
}

static void client_drop_role(int usb)
{
    if (!usb) mic_owner_gone(&console_mic, MIC_APP);
    pcm_clients_drop(&audio_clients, usb);
    if (!usb) {
        app_control = -1; app_framed = 0; app_level_next_ms = 0;
        app_parser = app_sent_parser = (voice_relay_parser){0}; app_tx_len = 0;
    }
    client_flags();
    external_select();
}

static void client_drop(void)
{
    client_drop_role(audio_clients.controller.fd >= 0);
}

// Independent authentication slots prevent one parked listener starving the others.
typedef struct {
    int fd, role;
    char key[CORE_KEY_LEN + 2];
    size_t len;
    int64_t at;
} audio_pending;
static audio_pending pending_slots[3] = {{.fd=-1}, {.fd=-1,.role=1}, {.fd=-1,.role=2}};
static void pending_drop(audio_pending *p)
{
    if (p->fd >= 0)
        close(p->fd);
    p->fd = -1;
    p->len = 0;
}

static void check_pending_one(audio_pending *p)
{
    if (p->fd < 0)
        return;
    if (now_ms() - p->at >= 2000) { pending_drop(p); return; }
    size_t wanted = CORE_KEY_LEN + (p->role == 1 ? 0 : 2);
    ssize_t r = recv(p->fd, p->key + p->len, wanted - p->len, MSG_DONTWAIT);
    if (r > 0)
        p->len += (size_t)r;
    else if (r == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
        pending_drop(p);
        return;
    }
    int framed = !p->role && p->len && p->key[0] == '@';
    if (p->len < wanted) {
        if (now_ms() - p->at > 2000) {
            LOG("voice audio: refused a connection that sent no key");
            pending_drop(p);
        }
        return;
    }
    size_t prefix = p->role == 1 ? 0 : 2;
    if ((prefix && (p->key[1] != VOICE_RELAY_VERSION ||
         (p->key[0] != '@' && (p->role != 0 || p->key[0] != '#')))) ||
        !core_key_ok(p->key + prefix, p->len - prefix)) {
        LOG("voice audio: refused a connection with the wrong key");
        pending_drop(p);
        return;
    }
    if (p->role == 2) {
        int one = 1;
#ifdef SO_NOSIGPIPE
        if (setsockopt(p->fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one) != 0) { pending_drop(p); return; }
#endif
        if (relay_client.fd >= 0 || send(p->fd, "OK", 2, RELAY_SEND_FLAGS) != 2) {
            pending_drop(p); return;
        }
        setsockopt(p->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        relay_client.fd = p->fd;
        p->fd = -1; p->len = 0;
        relay_control = -1;
        relay_log_ms = now_ms();
        relay_play_bytes = relay_mic_bytes = 0;
        LOG("voice relay: connected");
        relay_pick_finish(1, "connected");
        external_select();
        relay_controls();
        relay_flush();
        return;
    }
    if (p->role) {
        // parked: enable cv_usb_audio_enabled() before admitting USB bridge clients.
        int busy = !cv_usb_audio_enabled() || (audio_clients.controller.fd >= 0) || vau_usb_blocked();
#ifdef __PROSPERO__
        busy = busy || bc_holds_controller();
#endif
        /* Acknowledgement gates USB takeover in the client. Existing app
         * clients on 9042 retain their original key-then-PCM protocol. */
        if (busy || send(p->fd, "OK", 2, MSG_DONTWAIT | MSG_NOSIGNAL) != 2) {
            LOG("voice audio: USB PCM unavailable");
            pending_drop(p);
            return;
        }
    }
    // Replacing a mic-owning socket would discard its only close-ACK path.
    if (!p->role && audio_clients.app.fd >= 0 &&
        (console_mic.owner == MIC_APP || console_mic.waiting == MIC_APP)) {
        pending_drop(p); return;
    }
    // Version admission precedes socket replacement and every route/mic change.
    if (framed && send(p->fd, "OK", 2, RELAY_SEND_FLAGS) != 2) {
        pending_drop(p); return;
    }
    int one = 1;
    setsockopt(p->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    if (pcm_clients_take(&audio_clients, p->fd, p->role) < 0) {
        pending_drop(p);
        return;
    }
    if (!p->role) {
        app_control = -1; app_framed = framed; app_level_next_ms = 0;
        app_parser = app_sent_parser = (voice_relay_parser){0}; app_tx_len = 0;
    }
    client_flags();
    external_select();
    p->fd = -1;
    p->len = 0;
    LOG("voice audio: %s PCM connected", p->role ? "USB" : "app");
}

static void check_pending(void)
{
    for (unsigned i = 0; i < 3; ++i) {
        check_pending_one(&pending_slots[i]);
    }
}

static void accept_client(void)
{
    /* Relay, then USB, then app; all IPv4 loopback-only and key-authenticated. */
    for (int role = 2; role >= 0; --role) {
        audio_pending *p = &pending_slots[role];
        if (p->fd >= 0) continue;
        int listener = role == 2 ? relay_listen_fd : role ? usb_listen_fd : listen_fd;
        if (listener < 0)
            continue;
        struct pollfd ready = {.fd = listener, .events = POLLIN};
        if (poll(&ready, 1, 0) <= 0 || !(ready.revents & POLLIN)) continue;
        struct sockaddr_in a;
        socklen_t l = sizeof a;
        int fd = accept(listener, (struct sockaddr *)&a, &l);
        if (fd < 0)
            continue;
        if (!vau_loopback(a.sin_addr.s_addr)) {
            close(fd);
            continue;
        }
        int flags = fcntl(fd, F_GETFL, 0);
        if (flags >= 0) (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        p->fd = fd;
        p->role = role;
        p->at = now_ms();
    }
}

static int app_frame(void *context, uint8_t type, uint8_t flags, const uint8_t *data, unsigned n)
{
    (void)context; (void)flags;
    if (type == 'A') {
        if (n != 4) return 0;
        mic_owner_closed(&console_mic, MIC_APP, mic_owner_unpack(data));
    } else if (type == 'M') {
        if (n & 1) return 0;
        console_mic_select();
        if (mic_owner_granted(&console_mic, MIC_APP) && input_owner == ROUTE_APP &&
            input_fd == audio_clients.app.fd) {
            mic_push(data, n);
            st_mic_bytes += n;
        }
    }
    return 1;
}

static int app_sent(void *context, uint8_t type, uint8_t flags, const uint8_t *data, unsigned n)
{
    (void)context; (void)type; (void)flags; (void)data; (void)n;
    return 1;
}

static void app_flush(void)
{
    while (audio_clients.app.fd >= 0 && app_tx_len) {
        ssize_t n = send(audio_clients.app.fd, app_tx, app_tx_len, RELAY_SEND_FLAGS);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        if (n <= 0) {
            client_drop_role(0); return;
        }
        voice_relay_feed(&app_sent_parser, app_tx, (size_t)n, app_sent, NULL);
        memmove(app_tx, app_tx + n, app_tx_len - (size_t)n);
        app_tx_len -= (size_t)n;
    }
}

static int app_queue(uint8_t type, uint8_t flags, const void *data, unsigned n)
{
    if (audio_clients.app.fd < 0) return 0;
    if (n > VOICE_RELAY_MAX) { client_drop_role(0); return 0; }
    if (n + 4 > sizeof app_tx - app_tx_len)
        app_tx_len = voice_relay_prune_playback(app_tx, app_tx_len, &app_sent_parser);
    if (n + 4 > sizeof app_tx - app_tx_len) return 0;
    voice_relay_header(app_tx + app_tx_len, type, flags, n);
    if (n) memcpy(app_tx + app_tx_len + 4, data, n);
    app_tx_len += n + 4;
    return 1;
}

static void app_controls(void)
{
    console_mic_select();
    if (!app_framed) return;
    int flags = (attached && !deaf && output_owner == ROUTE_APP && output_fd == audio_clients.app.fd ? 1 : 0)
              | (mic_owner_granted(&console_mic, MIC_APP) ? 2 : 0);
    uint8_t control[12]; int32_t user; uint32_t identity;
    console_identity_control(control, &user, &identity);
    if ((app_control != flags || app_generation != console_mic.generation ||
         app_identity_user != user || app_identity_generation != identity) &&
        app_queue('C', (uint8_t)flags, control, sizeof control)) {
        app_control = flags;
        app_generation = console_mic.generation;
        app_identity_user = user;
        app_identity_generation = identity;
    }
    app_flush();
}

static void read_mic(void)
{
    uint8_t buf[4096];
    for (int usb = 0; usb < 2; ++usb) {
        pcm_client *socket = pcm_clients_socket(&audio_clients, usb);
        if ((usb || !app_framed) && socket != route_client_dir(input_owner, 1)) {
            socket->mic_stale = 1;
            client_discard(socket);
            client_flags();
            external_select();
            continue;
        }
        for (int i = 0; i < 8 && socket->fd >= 0; ++i) {
            ssize_t r = recv(socket->fd, buf, sizeof buf, MSG_DONTWAIT);
            if (r > 0) {
                if (!usb && app_framed) {
                    if (!voice_relay_feed(&app_parser, buf, (size_t)r, app_frame, NULL)) client_drop_role(0);
                    continue;
                }
                if (!usb && socket != route_client_dir(input_owner, 1)) continue;
                socket->mic_phase ^= (unsigned)(r & 1);
                size_t skip = mic_skip ? 1u : 0u;
                mic_skip = 0;
                mic_push(buf + skip, (size_t)r - skip);
                st_mic_bytes += (unsigned)((size_t)r - skip);
            } else if (r < 0 && errno == EINTR)
                continue;
            else if (r == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                LOG("voice audio: %s disconnected", usb ? "USB" : "app");
                client_drop_role(usb);
                break;
            } else
                break;
        }
    }
}

static void out_flush(void)
{
    pcm_client *socket = route_client(output_owner);
    if (socket == &relay_client) {
        while (out_len) {
            unsigned n = out_len > VOICE_RELAY_MAX ? VOICE_RELAY_MAX : (unsigned)out_len;
            if (!relay_queue('P', 0, out_buf, n)) { out_len = 0; break; }
            st_out_bytes += n;
            memmove(out_buf, out_buf + n, out_len - n); out_len -= n;
        }
        relay_flush();
        return;
    }
    if (socket == &audio_clients.app && app_framed) {
        while (out_len) {
            unsigned n = out_len > VOICE_RELAY_MAX ? VOICE_RELAY_MAX : (unsigned)out_len;
            if (!app_queue('P', 0, out_buf, n)) { out_len = 0; break; }
            st_out_bytes += n;
            memmove(out_buf, out_buf + n, out_len - n); out_len -= n;
        }
        app_flush();
        return;
    }
    while (socket && socket->fd >= 0 && out_len) {
        ssize_t w = send(socket->fd, out_buf, out_len, MSG_DONTWAIT);
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return;
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0) {
            LOG("voice audio: playback send failed (%d)", errno);
            client_drop_role(output_owner == ROUTE_CONTROLLER);
            return;
        }
        st_out_bytes += (unsigned)w;
        pcm_clients_sent(socket, (size_t)w);
        memmove(out_buf, out_buf + w, out_len - (size_t)w);
        out_len -= (size_t)w;
    }
}

static void out_push(const int16_t *stereo)
{
    if (out_len + OUT_FRAME_BYTES > sizeof out_buf) { // behind: the oldest frame goes
        memmove(out_buf, out_buf + OUT_FRAME_BYTES, out_len - OUT_FRAME_BYTES);
        out_len -= OUT_FRAME_BYTES;
    }
    memcpy(out_buf + out_len, stereo, OUT_FRAME_BYTES);
    out_len += OUT_FRAME_BYTES;
}

// Sends one Opus frame as a UDP packet. Nothing goes out while DAVE is up but not ready.
static int send_opus(const uint8_t *opus, size_t n)
{
    if (udp < 0 || (dave_version > 0 && (!encryptor || !dave_ready)))
        return 0;
    uint8_t pkt[VAU_MAX_PKT];
    size_t len = vau_build_packet(dave_version > 0 ? encryptor : NULL, key, my_ssrc, seq, ts, counter, opus, n,
                                  pkt, sizeof pkt);
    if (!len) {
        st_seal_fail++;
        return 0;
    }
    counter++;
    seq++;
    ts += VAU_FRAME;
    if (!rtp_next_ms)
        rtp_next_ms = now_ms();
    rtp_next_ms += TICK_MS;
    if (send(udp, pkt, len, MSG_DONTWAIT) < 0) {
        udp_error("send");
        return 0;
    }
    st_sent++;
    last_self_ms = now_ms();
    return 1;
}

static void onset_clear(void)
{
    pending_head = pending_count = pre_head = pre_count = 0;
    start_ticket = 0;
    onset_log = 0;
}

static void mic_state_reset(void)
{
    onset_clear();
    vad.hang = vad_on = audio_ok = onset_abandoned = 0;
    req_head = req_count = 0;
    mic_head = mic_count = 0;
    mic_carry = -1;
    pcm_client *socket = route_client_dir(input_owner, 1);
    mic_skip = socket ? (int)socket->mic_phase : 0;
    vau_speaking_drain();
}

// Speech over: five silence frames (sent as they are), then SPEAKING off.
static void speak_stop(void)
{
    static const uint8_t silence[3] = {0xf8, 0xff, 0xfe};
    vad_on = 0;
    if (audio_ok)
        for (int i = 0; i < 5; i++)
            send_opus(silence, sizeof silence);
    audio_ok = 0;
    onset_clear();
    req_push(0);
}

static void pending_expire_at(int64_t at)
{
    if (vad_on && !audio_ok && at - speech_trip_ms >= VAU_SPEAK_WAIT_MS) {
        LOG("voice audio: onset abandoned, SPEAKING not sent within %d ms", VAU_SPEAK_WAIT_MS);
        speak_stop();
        onset_abandoned = 1; // Wait for this utterance to end; do not log/retry every tick.
    }
}

static void pending_expire(void) { pending_expire_at(now_ms()); }

static void pending_push(const int16_t *pcm)
{
    // Preserve the onset if the sender stalls; newer frames beyond the bound go.
    if (pending_count == VAU_PENDING_FRAMES)
        return;
    memcpy(pending_pcm[(pending_head + pending_count) % VAU_PENDING_FRAMES], pcm,
           sizeof pending_pcm[0]);
    pending_count++;
}

static void pending_flush(uint8_t *scratch)
{
    if (dave_dirty) refresh_keys();
    if (!attached || mute || system_mute || deaf || !audio_ok || !enc_opus || udp_dead ||
        (dave_version > 0 && (!encryptor || !dave_ready)))
        return;
    while (pending_count) {
        int n = opus_encode(enc_opus, pending_pcm[pending_head], VAU_FRAME, scratch, VAU_MAX_PKT);
        pending_head = (pending_head + 1) % VAU_PENDING_FRAMES;
        pending_count--;
        if (n > 0 && send_opus(scratch, (size_t)n) && onset_log) {
            LOG("voice audio: onset VAD->SPEAKING %lld ms, VAD->first audio %lld ms",
                (long long)(speaking_sent_ms - speech_trip_ms),
                (long long)(now_ms() - speech_trip_ms));
            onset_log = 0; // One timing line per speech start, never per packet.
        }
        if (udp_dead)
            break;
    }
}

// One 20 ms mic frame. The VAD decides; SPEAKING goes out before the first audio.
// The input volume (prefs mic_gain) comes first, so the VAD hears what the call will.
static void mic_process(const int16_t *in, uint8_t *scratch, int captured)
{
    int16_t pcm[VAU_FRAME];
    int gain = prefs_get("mic_gain"); // 5 = as captured
    int sensitivity = prefs_get("mic_sensitivity");
    vad.threshold = RMS_THRESHOLD * powf(10.0f, -(sensitivity - 5) * 2.0f / 20.0f);
    int64_t energy = 0;
    unsigned peak = 0, clipped = 0;
    for (int i = 0; i < VAU_FRAME; i++) {
        int raw = in[i];
        energy += (int64_t)raw * raw;
        unsigned abs_raw = (unsigned)(raw < 0 ? -raw : raw);
        if (abs_raw > peak)
            peak = abs_raw;
        int v = raw * gain / 5;
        clipped += v > 32767 || v < -32768;
        pcm[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    }
    // Selected input, before gain/AGC; synthetic gap frames are not capture.
    const int64_t level_ms = now_ms();
    if (captured && mic_wanted && app_framed && audio_clients.app.fd >= 0 &&
        level_ms >= app_level_next_ms) {
        const double normalized = sqrt((double)energy / VAU_FRAME) / 6000.0;
        const unsigned level = normalized >= 1.0 ? 65535 : (unsigned)(normalized * 65535.0);
        const uint8_t payload[2] = {(uint8_t)level, (uint8_t)(level >> 8)};
        if (app_queue('L', 0, payload, sizeof payload)) {
            // Average ~15 Hz on the 20 ms engine clock, without catch-up bursts.
            app_level_next_ms = (app_level_next_ms && level_ms - app_level_next_ms < 67)
                                    ? app_level_next_ms + 67 : level_ms + 67;
        }
    }
    int sp = vau_vad_frame(&vad, pcm, VAU_FRAME);
    // The VAD heard the mic as set; the call gets it at a normal speaking level. A new
    // source starts from unity (an AirPods mic is ~10 dB quieter than a wired one).
    if (agc_owner != input_owner) {
        agc = (mic_agc){0};
        agc_owner = input_owner;
    }
    const float agc_db = prefs_get("mic_agc") ? mic_agc_apply(&agc, pcm, VAU_FRAME, sp, 3.0f * vad.threshold) : 0.0f;
    if (attached && captured) {
        double rms = sqrt((double)energy / VAU_FRAME);
        st_mic.rms_sum += rms;
        if (rms > st_mic.rms_max)
            st_mic.rms_max = rms;
        if (peak > st_mic.peak)
            st_mic.peak = peak;
        st_mic.clipped += clipped;
        st_mic.frames++;
        st_mic.open += sp != 0;
        st_mic.gain = gain;
        st_mic.threshold = vad.threshold;
        st_mic.agc_db = agc_db;
        st_mic.source = input_owner == ROUTE_CONTROLLER ? "controller_usb"
                        : input_owner == VAU_EXT_USB ? "usb_headset"
                        : input_owner == VAU_EXT_BT ? "bt"
                        : input_owner == VAU_EXT_REMOTE_PLAY ? "remote_play" : "app";
    }
    pending_expire();
    if (onset_abandoned) {
        if (sp)
            return;
        onset_abandoned = 0;
    }
    if (sp && !vad_on) {
        vad_on = 1;
        audio_ok = 0;
        speech_trip_ms = now_ms();
        onset_log = 1;
        // Advance over the pause once, using capture time, not the delayed send time.
        // All pre-roll, queued and live frames then get consecutive RTP timestamps.
        int64_t first_ms = speech_trip_ms - pre_count * TICK_MS;
        if (!rtp_next_ms)
            rtp_next_ms = first_ms;
        else if (first_ms > rtp_next_ms) {
            uint32_t frames = (uint32_t)((first_ms - rtp_next_ms) / TICK_MS);
            ts += frames * VAU_FRAME;
            rtp_next_ms += (int64_t)frames * TICK_MS;
        }
        for (int i = 0; i < pre_count; i++)
            pending_push(pre_roll[(pre_head + i) % VAU_PREROLL_FRAMES]);
        pre_head = pre_count = 0;
        req_push(1);
    }
    if (!sp) {
        if (vad_on)
            speak_stop();
        if (pre_count == VAU_PREROLL_FRAMES) {
            pre_head = (pre_head + 1) % VAU_PREROLL_FRAMES;
            pre_count--;
        }
        memcpy(pre_roll[(pre_head + pre_count) % VAU_PREROLL_FRAMES], pcm, sizeof pcm);
        pre_count++;
        return;
    }
    pending_push(pcm); // Includes the triggering frame, even while SPEAKING is in flight.
    pending_flush(scratch);
}

static void mic_frame(const int16_t *in, uint8_t *scratch)
{
    mic_process(in, scratch, 1);
}

static void tx(void)
{
    if (mute || system_mute || deaf) { // muted, or deafened (which implies muted, as in Discord): drop the mic
        if (vad_on)
            speak_stop();
        onset_clear();
        vad.hang = onset_abandoned = 0;
        mic_count = 0;
        return;
    }
    uint8_t scratch[VAU_MAX_PKT];
    pending_expire();
    pending_flush(scratch);
    int16_t f[VAU_FRAME];
    if (mic_count > MIC_LAG_FRAMES * VAU_FRAME) { // fell behind: the oldest audio goes, not the delay
        int drop = mic_count - 2 * VAU_FRAME;
        mic_head = (mic_head + drop) % MIC_CAP;
        mic_count -= drop;
    }
    for (int k = 0; k < 2 && mic_count >= VAU_FRAME; k++) {
        for (int i = 0; i < VAU_FRAME; i++)
            f[i] = mic[(mic_head + i) % MIC_CAP];
        mic_head = (mic_head + VAU_FRAME) % MIC_CAP;
        mic_count -= VAU_FRAME;
        mic_frame(f, scratch);
    }
    // The app sends 5 ms grains, so a tick often finds a little under a frame: wait for it.
    // Only a real gap (the app stopped sending) is filled with silence, so the hang time runs out.
    if (mic_count < VAU_FRAME && (vad_on || onset_abandoned) && now_ms() - mic_last_ms > MIC_GAP_MS) {
        memset(f, 0, sizeof f);
        mic_process(f, scratch, 0);
    }
}

// Every UDP datagram waiting: transport open, decrypt, decode, queue for the mixer.
static void stats(int64_t now)
{
    if (now - st_at < 5000)
        return;
    if (st_at)
        LOG("voice audio: 5 s rx %u (no peer %u, no key %u, open failed %u) decoded %u mixed %u to app %u B, "
            "mic %u B, sent %u (seal failed %u)", st_rx, st_nopeer, st_nokey, st_open_fail, st_decoded, st_mixed,
            st_out_bytes, st_mic_bytes, st_sent, st_seal_fail);
    st_rx = st_nopeer = st_nokey = st_open_fail = st_decoded = st_mixed = st_out_bytes = st_mic_bytes = st_sent = 0;
    st_seal_fail = 0;
    if (attached && st_mic.frames)
        LOG("voice mic: 5 s raw RMS mean %.1f max %.1f peak %u, clipped %u, gate %u/%u, threshold %.1f gain %d agc %+.1f dB source %s",
            st_mic.rms_sum / st_mic.frames, st_mic.rms_max, st_mic.peak, st_mic.clipped,
            st_mic.open, st_mic.frames, st_mic.threshold, st_mic.gain, st_mic.agc_db, st_mic.source);
    memset(&st_mic, 0, sizeof st_mic);
    st_at = now;
}

// Audio from an ssrc nobody announced (op 5 only comes when someone starts speaking, so
// whoever was already talking when we joined stays unknown). Each sender's DAVE key opens
// only their own frames, so try the users still without an ssrc; without DAVE, the only
// such user is it. Fills opus/len on a match. Only RTP audio (payload type 120) is tried.
static peer *identify(uint32_t ssrc, const uint8_t *pkt, size_t n, uint8_t *opus, size_t cap, size_t *len)
{
    if (n < 12 || (pkt[1] & 0x7f) != 0x78)
        return NULL;
    peer *only = NULL;
    int unmapped = 0;
    for (int i = 0; i < MAX_PEERS; i++) {
        peer *p = &peers[i];
        if (!p->used || p->ssrc)
            continue;
        unmapped++;
        only = p;
        if (dave_version <= 0)
            continue;
        if (!p->keyed)
            peer_key(p);
        if (p->keyed && (*len = vau_open_packet(p->dave, key, pkt, n, opus, cap, NULL)) > 0) {
            p->ssrc = ssrc;
            LOG("voice audio: matched an unannounced sender by their DAVE key");
            return p;
        }
    }
    if (dave_version <= 0 && unmapped == 1 && (*len = vau_open_packet(NULL, key, pkt, n, opus, cap, NULL)) > 0) {
        only->ssrc = ssrc;
        return only;
    }
    static uint32_t logged;
    if (ssrc != logged) { // once per sender: why their audio is still unmatched
        int keyed = 0;
        for (int i = 0; i < MAX_PEERS; i++)
            keyed += peers[i].used && !peers[i].ssrc && peers[i].keyed;
        LOG("voice audio: ssrc %u unmatched: %d users without ssrc, %d keyed, DAVE v%d, %zu bytes", ssrc,
            unmapped, keyed, dave_version, n);
        logged = ssrc;
    }
    return NULL;
}

static void rx(void)
{
    uint8_t pkt[VAU_MAX_PKT], opus[VAU_MAX_PKT];
    int16_t pcm[2 * VAU_FRAME];
    for (int i = 0; i < 64 && udp >= 0; i++) {
        ssize_t n = recv(udp, pkt, sizeof pkt, MSG_DONTWAIT);
        if (n < 0) {
            udp_error("receive");
            break;
        }
        if (n < 12 || deaf || !attached)
            continue;
        st_rx++;
        uint32_t ssrc = (uint32_t)pkt[8] << 24 | (uint32_t)pkt[9] << 16 | (uint32_t)pkt[10] << 8 | pkt[11];
        peer *p = peer_by_ssrc(ssrc);
        size_t m = 0;
        if (!p && !(p = identify(ssrc, pkt, (size_t)n, opus, sizeof opus, &m))) {
            missing_audio(NULL, ssrc, pkt, (size_t)n);
            st_nopeer++;
            continue;
        }
        if (!m) {
            if (dave_version > 0) {
                if (!p->keyed)
                    peer_key(p);
                if (!p->keyed) {
                    missing_audio(p, ssrc, pkt, (size_t)n);
                    st_nokey++;
                    continue;
                }
            }
            m = vau_open_packet(dave_version > 0 ? p->dave : NULL, key, pkt, (size_t)n, opus, sizeof opus, NULL);
            if (!m) {
                st_open_fail++;
                continue;
            }
        }
        if (!p->dec && !(p->dec = vau_decoder_new()))
            continue;
        if (opus_decode(p->dec, opus, (opus_int32)m, pcm, VAU_FRAME, 0) != VAU_FRAME)
            continue;
        vau_fifo_push(&p->fifo, pcm);
        st_decoded++;
        p->heard_ms = now_ms();
    }
}

// Mix every speaker's next frame at the call volume (prefs call_volume), play it, and
// flush what the socket takes.
static void play(void)
{
    int32_t acc[2 * VAU_FRAME] = {0};
    int16_t f[2 * VAU_FRAME], out[2 * VAU_FRAME];
    int any = 0;
    for (int i = 0; i < MAX_PEERS; i++)
        if (peers[i].used && vau_fifo_pop(&peers[i].fifo, f)) {
            vau_mix_add(acc, f);
            any = 1;
        }
    const int volume = prefs_get("call_volume"); // 5 = as received
    if (any && volume != 5)
        for (int i = 0; i < 2 * VAU_FRAME; i++)
            acc[i] = acc[i] * volume / 5; // the limiter keeps headroom for the game
    vau_mix_out(acc, out); // silence also releases the limiter
    if (any && (output_owner & (VAU_EXT_BT | VAU_EXT_REMOTE_PLAY | VAU_EXT_USB))) {
        pthread_mutex_lock(&ext_mu);
        ds5_pcm_receive(&ext_out, (const uint8_t *)out, sizeof out); // little endian
        pthread_mutex_unlock(&ext_mu);
        st_out_bytes += sizeof out;
        st_mixed++;
    } else if (output_fd >= 0 && (any || (output_owner == ROUTE_APP && output_fd == relay_client.fd))) {
        // Keep the relay clock running between speech bursts; otherwise every
        // pause drains its jitter buffer and loses the next speech onset.
        if (output_owner == ROUTE_CONTROLLER) // Only the controller worker; PS5 app output uses system volume.
            headset_volume_apply(&controller_volume, out, VAU_FRAME, 2, prefs_get("headset_volume"));
        out_push(out);
        st_mixed++;
    }
    out_flush();
}

static void keepalive(int64_t now)
{
    if (udp < 0 || now - last_ka_ms < KEEPALIVE_MS)
        return;
    uint8_t k[8] = {0};
    k[0] = (uint8_t)ka_counter;
    k[1] = (uint8_t)(ka_counter >> 8);
    k[2] = (uint8_t)(ka_counter >> 16);
    k[3] = (uint8_t)(ka_counter >> 24);
    ka_counter++;
    if (send(udp, k, sizeof k, MSG_DONTWAIT) < 0)
        udp_error("keepalive");
    last_ka_ms = now;
}

// Moves the device's mic samples into the mic ring (bytes, as the app sends them).
static void read_ext_mic(void)
{
    if (!(input_owner & (VAU_EXT_BT | VAU_EXT_REMOTE_PLAY | VAU_EXT_USB)))
        return;
    uint8_t b[2 * 1024];
    for (;;) {
        pthread_mutex_lock(&ext_mu);
        int n = ext_mic_count < 1024 ? ext_mic_count : 1024;
        for (int i = 0; i < n; i++) {
            uint16_t v = (uint16_t)ext_mic[(ext_mic_head + i) % MIC_CAP];
            b[2 * i] = (uint8_t)v;
            b[2 * i + 1] = (uint8_t)(v >> 8);
        }
        ext_mic_head = (ext_mic_head + n) % MIC_CAP;
        ext_mic_count -= n;
        pthread_mutex_unlock(&ext_mu);
        if (!n)
            return;
        mic_push(b, 2 * (size_t)n);
        st_mic_bytes += 2u * (unsigned)n;
    }
}

// mu held. Both mute sources discard queued speech before another frame can leave.
static void mute_update(void)
{
    mic_wanted_update();
    if (mute || system_mute || deaf) {
        if (vad_on)
            speak_stop();
        onset_clear();
        vad.hang = onset_abandoned = 0;
        mic_count = 0;
        mic_skip = mic_carry >= 0 || mic_skip;
        mic_carry = -1;
    }
}

// Polling and the core controller share sys_mu across read, switch and apply.
// Order: sys_mu, then mu or voice.c's lock; never hold mu while notifying voice.c.
static pthread_mutex_t sys_mu = PTHREAD_MUTEX_INITIALIZER;

// Voice lock held, mu not held: publish audio and UI state as one transaction.
void vau_apply_system_mute(int muted)
{
    pthread_mutex_lock(&mu);
    int changed = system_mute != muted;
    system_mute = muted;
    if (changed)
        mute_update();
    pthread_mutex_unlock(&mu);
    if (changed)
        LOG("voice audio: controller mute %s", muted ? "on" : "off");
}

static void system_mute_update(int muted) { voice_set_system_mute(muted); }

#ifndef __PROSPERO__
// Deterministic host checks; the fallback models one console user.
static int (*system_mute_set_hook)(int muted);
static void (*system_mute_end_hook)(void);
static int system_mute_readback = -1;
static void (*system_mute_before_hook)(int32_t user, int muted);
static int (*system_mute_fg_hook)(int32_t *user);
static int (*system_mute_get_user_hook)(int32_t user, int *muted);
static int (*system_mute_switch_user_hook)(int32_t user, int muted);
#endif

// One controller lock covers every console read/switch/readback, including polling.
// Normal requests use trylock; leave/shutdown wait. Intent stays under the voice lock.
int vau_system_mute_begin(int wait)
{
    return (wait ? pthread_mutex_lock(&sys_mu) : pthread_mutex_trylock(&sys_mu)) == 0;
}
void vau_system_mute_end(void)
{
#ifndef __PROSPERO__
    if (system_mute_end_hook) system_mute_end_hook();
#endif
    pthread_mutex_unlock(&sys_mu);
}

int vau_system_mute_user(int32_t *user)
{
#ifndef __PROSPERO__
    if (system_mute_fg_hook) return system_mute_fg_hook(user);
#endif
    *user = console_effective_user();
    return *user >= 0 ? 0 : -1;
}

static int system_mute_get(int32_t user, int *muted)
{
#ifdef __PROSPERO__
    uint8_t status[8] = {0};
    int rc = sceShellCoreUtilGetUmmStatus(user, status);
    if (!rc) *muted = status[0] == 2;
    return rc;
#else
    if (system_mute_get_user_hook) return system_mute_get_user_hook(user, muted);
    *muted = system_mute;
    return 0;
#endif
}

// Controller lock held, neither voice nor audio lock held. Read first, switch only
// if different, then read back. Report attempted writes separately from confirmation.
int vau_system_mute_set(int32_t user, int muted, int publish, int *attempted)
{
    int now = -1, rc = system_mute_get(user, &now);
    int switched = 0;
    *attempted = 0;
#ifndef __PROSPERO__
    if (system_mute_before_hook) system_mute_before_hook(user, muted);
#endif
    if (!rc && now != muted) {
        *attempted = 1;
#ifdef __PROSPERO__
        rc = sceShellCoreUtilSwitchMicMute(user, muted ? 0 : 1);
        switched = !rc;
        if (!rc) rc = system_mute_get(user, &now);
#else
        rc = system_mute_switch_user_hook ? system_mute_switch_user_hook(user, muted) :
             system_mute_set_hook ? system_mute_set_hook(muted) : -1;
        switched = !rc;
        if (!rc) {
            if (system_mute_get_user_hook) rc = system_mute_get(user, &now);
            else now = system_mute_readback >= 0 ? system_mute_readback : muted;
        }
#endif
    }
    int32_t foreground;
    if (publish && !rc && !vau_system_mute_user(&foreground) && foreground == user)
        system_mute_update(now); // another user's release must not affect active audio
    LOG("voice audio: user %x mute %d rc=0x%x now %d", (unsigned)user, muted, (unsigned)rc, now);
    return !rc && now == muted ? 0 : switched ? VAU_MUTE_UNCONFIRMED : -1;
}

void vau_system_mute_poll(void)
{
    static int64_t next;
    int64_t now = now_ms();
    if (now < next)
        return;
    next = now + 250;
    if (!vau_system_mute_begin(0))
        return;
    int muted;
    int32_t user, foreground;
    if (!vau_system_mute_user(&user) && !system_mute_get(user, &muted)) {
        if (!muted) voice_console_unmuted(user); // observed release cancels stale retries
        if (!vau_system_mute_user(&foreground) && foreground == user)
            system_mute_update(muted); // discard a stale foreground sample
    }
    vau_system_mute_end();
}

static void tick(void)
{
    accept_client();
    check_pending();
    external_select();
    read_mic();
    relay_read();
    external_select();
    app_controls();
    relay_tick();
    read_ext_mic();
    if (!attached) { // no call: the mic is not wanted
        mic_count = 0;
        return;
    }
    if (dave_dirty)
        refresh_keys();
    rx();
    if (!deaf)
        play();
    tx();
    keepalive(now_ms());
    stats(now_ms());
}

static void relay_pick_service(void);

static void *engine_main(void *arg)
{
    (void)arg;
    int64_t next = now_ms();
    for (;;) {
        next += TICK_MS;
        int64_t left = next - now_ms();
        if (left > 0)
            usleep((useconds_t)left * 1000);
        else if (left < -100) // far behind (suspended): start again from now
            next = now_ms();
        pthread_mutex_lock(&mu);
        tick();
        pthread_mutex_unlock(&mu);
    }
    return NULL;
}

// Bind slow overlay observations to the pick that existed before the read.
static void relay_service_check(void)
{
    pthread_mutex_lock(&mu);
    unsigned call = relay_call_active;
    unsigned pick_seq = relay_pick.seq, activation = relay_pick.activation;
    pthread_mutex_unlock(&mu);
    const char *state = overlay_state();
    pthread_mutex_lock(&mu);
    if (relay_pick.pending && relay_pick.preference_token && relay_pick.seq == pick_seq && relay_pick.activation == activation && !strcmp(state, "off")) relay_pick_finish(0, "overlay off");
    relay_notice_tick(call, now_ms(), state);
    pthread_mutex_unlock(&mu);
}

// Disk, preferences and loader calls never run on the 20 ms audio clock.
static void *relay_service_main(void *unused)
{
    (void)unused;
    int64_t next_check = 0;
    for (;;) {
        relay_pick_service();
        if (now_ms() >= next_check) {
            relay_service_check();
            next_check = now_ms() + 1000;
        }
        usleep(20000);
    }
    return NULL;
}

static int listen_loopback(int port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) != 0 || listen(fd, 1) != 0) {
        close(fd);
        return -1;
    }
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    return fd;
}

void vau_init(void)
{
    if (vau_speaking_fd() < 0)
        LOG("voice audio: SPEAKING wake pipe unavailable, using 20 ms polling");
    enc_opus = vau_encoder_new();
    if (!enc_opus)
        LOG("voice audio: Opus encoder failed, no audio");
    listen_fd = listen_loopback(VAU_PORT);
    usb_listen_fd = cv_usb_audio_enabled() ? listen_loopback(VAU_USB_PORT) : -1;
    relay_listen_fd = listen_loopback(VOICE_RELAY_PORT);
    if (relay_listen_fd < 0) LOG("voice relay: listener unavailable port=%d", VOICE_RELAY_PORT);
    if (cv_usb_audio_enabled() && usb_listen_fd < 0)
        LOG("voice audio: USB PCM listener unavailable on 127.0.0.1:%d", VAU_USB_PORT);
    if (listen_fd < 0)
        LOG("voice audio: cannot listen on 127.0.0.1:%d (errno %d)", VAU_PORT, errno);
    else
        LOG("voice audio: listening on 127.0.0.1:%d", VAU_PORT);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 1024 * 1024);
    pthread_t service;
    if (pthread_create(&service, &attr, relay_service_main, NULL) != 0)
        LOG("voice relay: control service failed to start");
    pthread_t th;
    if (pthread_create(&th, &attr, engine_main, NULL) != 0)
        LOG("voice audio: engine thread failed, no audio");
    pthread_attr_destroy(&attr);
}

void vau_lock(void)
{
    pthread_mutex_lock(&mu);
}

void vau_unlock(void)
{
    pthread_mutex_unlock(&mu);
}

void vau_attach(int fd, const uint8_t k[32], uint32_t ssrc, const char *self, int version)
{
    pthread_mutex_lock(&mu);
    // No session from before (its owner may destroy it), and no frame in the clear before
    // vau_dave_state hands over this connection's.
    session = NULL;
    key_recovery_peer = -1;
    key_recoveries = 0;
    key_epoch_ms = key_retry_ms = now_ms();
    dave_version = version;
    dave_ready = 0;
    udp_dead = 0;
    peers_clear();
    voice_limiter.gain = 0;
    if (encryptor)
        daveEncryptorDestroy(encryptor);
    encryptor = daveEncryptorCreate();
    if (encryptor) {
        daveEncryptorAssignSsrcToCodec(encryptor, ssrc, DAVE_CODEC_OPUS);
        daveEncryptorSetPassthroughMode(encryptor, false);
    }
    udp = fd;
    // Every UDP operation uses MSG_DONTWAIT, independent of descriptor flags.
    memcpy(key, k, sizeof key);
    my_ssrc = ssrc;
    snprintf(self_id, sizeof self_id, "%s", self ? self : "");
    attached = 1;
    mic_wanted_update();
    memset(&st_mic, 0, sizeof st_mic);
    st_at = now_ms();
    dave_dirty = 1;
    pthread_mutex_lock(&ext_mu);
    mic_state_reset();
    mic_last_ms = 0;
    ext_mic_head = ext_mic_count = 0;
    external_buffers_reset();
    pthread_mutex_unlock(&ext_mu);
    rtp_next_ms = 0;
    last_ka_ms = now_ms();
    pthread_mutex_unlock(&mu);
}

void vau_detach(void)
{
    pthread_mutex_lock(&mu);
    attached = 0;
    key_recovery_peer = -1;
    key_recoveries = 0;
    key_epoch_ms = key_retry_ms = 0;
    mic_wanted_update();
    udp = -1;
    session = NULL;
    dave_version = dave_ready = 0;
    peers_clear();
    if (encryptor)
        daveEncryptorDestroy(encryptor);
    encryptor = NULL;
    pthread_mutex_lock(&ext_mu);
    mic_state_reset();
    mic_last_ms = 0;
    ext_mic_head = ext_mic_count = 0;
    external_buffers_reset();
    pthread_mutex_unlock(&ext_mu);
    app_controls();
    relay_controls();
    pthread_mutex_unlock(&mu);
}

void vau_dave_state(DAVESessionHandle s, int version, int ready, unsigned epoch)
{
    pthread_mutex_lock(&mu);
    if (session != s || dave_epoch != epoch || dave_ready != ready || dave_version != version) {
        // key_recoveries stays: each re-add makes a new epoch, so resetting here would loop.
        // It resets on attach/detach and when the missing key arrives (peer_key).
        key_recovery_peer = -1;
        key_epoch_ms = key_retry_ms = now_ms();
        for (int i = 0; i < MAX_PEERS; i++) {
            peers[i].missing_since = peers[i].missing_last = 0;
            peers[i].missing_packets = 0;
        }
    }
    dave_epoch = epoch;
    session = s;
    dave_version = version;
    dave_ready = ready;
    dave_dirty = 1;
    pthread_mutex_unlock(&mu);
}

void vau_set_flags(int m, int d)
{
    pthread_mutex_lock(&mu);
    if (d && !deaf) {
        for (int i = 0; i < MAX_PEERS; ++i)
            memset(&peers[i].fifo, 0, sizeof peers[i].fifo);
        pthread_mutex_lock(&ext_mu);
        external_buffers_reset();
        pthread_mutex_unlock(&ext_mu);
        // Force a playback-off C before any later playback-on C.
        deaf = d;
        mic_wanted_update();
        app_controls();
        relay_controls();
    }
    mute = m;
    deaf = d;
    mute_update();
    pthread_mutex_unlock(&mu);
}

void vau_map_ssrc(uint32_t ssrc, const char *user_id)
{
    pthread_mutex_lock(&mu);
    if (ssrc && user_id && strcmp(user_id, self_id) != 0) {
        peer *p = NULL;
        for (int i = 0; i < MAX_PEERS && !p; i++)
            if (peers[i].used && strcmp(peers[i].user, user_id) == 0)
                p = &peers[i];
        for (int i = 0; i < MAX_PEERS && !p; i++)
            if (!peers[i].used)
                p = &peers[i];
        if (p) {
            if (!p->used)
                memset(&p->fifo, 0, sizeof p->fifo);
            p->used = 1;
            p->ssrc = ssrc;
            snprintf(p->user, sizeof p->user, "%s", user_id);
        }
    }
    pthread_mutex_unlock(&mu);
}

void vau_expect_user(const char *user_id)
{
    pthread_mutex_lock(&mu);
    int known = !user_id || strcmp(user_id, self_id) == 0;
    for (int i = 0; i < MAX_PEERS && !known; i++)
        known = peers[i].used && strcmp(peers[i].user, user_id) == 0;
    for (int i = 0; i < MAX_PEERS && !known; i++)
        if (!peers[i].used) {
            memset(&peers[i].fifo, 0, sizeof peers[i].fifo);
            peers[i].used = 1;
            peers[i].ssrc = 0; // learned from op 5, or from their audio (identify)
            snprintf(peers[i].user, sizeof peers[i].user, "%s", user_id);
            known = 1;
        }
    pthread_mutex_unlock(&mu);
}

void vau_forget_user(const char *user_id)
{
    pthread_mutex_lock(&mu);
    for (int i = 0; user_id && i < MAX_PEERS; i++)
        if (peers[i].used && strcmp(peers[i].user, user_id) == 0)
            peer_free(&peers[i]);
    pthread_mutex_unlock(&mu);
}

int vau_take_speaking(int *speaking, uint32_t *ssrc, uint64_t *ticket)
{
    pthread_mutex_lock(&mu);
    int got = req_count > 0;
    if (got) {
        speak_req r = reqs[req_head];
        req_head = (req_head + 1) % REQ_CAP;
        req_count--;
        *speaking = r.speaking;
        *ssrc = r.ssrc;
        *ticket = r.ticket;
    }
    pthread_mutex_unlock(&mu);
    return got;
}

void vau_speaking_sent(uint64_t ticket)
{
    int64_t sent_ms = now_ms(); // Capture before waiting for the engine mutex.
    pthread_mutex_lock(&mu);
    pending_expire_at(sent_ms);
    if (attached && vad_on && ticket && ticket == start_ticket) {
        speaking_sent_ms = sent_ms;
        audio_ok = 1;
        start_ticket = 0;
        uint8_t scratch[VAU_MAX_PKT];
        pending_flush(scratch); // Release immediately, without waiting for another mic frame.
    }
    pthread_mutex_unlock(&mu);
}

int vau_speaking_pending(void)
{
    pthread_mutex_lock(&mu);
    int n = req_count;
    pthread_mutex_unlock(&mu);
    return n > 0;
}

int vau_speaking(char ids[][VAU_ID], int max)
{
    int n = 0;
    int64_t t = now_ms();
    pthread_mutex_lock(&mu);
    if (attached && max > 0 && t - last_self_ms <= SPEAK_MS) {
        snprintf(ids[n++], VAU_ID, "%s", self_id);
    }
    for (int i = 0; i < MAX_PEERS && n < max; i++)
        if (peers[i].used && peers[i].heard_ms && t - peers[i].heard_ms <= SPEAK_MS)
            snprintf(ids[n++], VAU_ID, "%s", peers[i].user);
    pthread_mutex_unlock(&mu);
    return n;
}

// mu held. Automatic input deliberately follows the legacy output winner,
// including app mic behind a playback-only USB headset (even when BT is ready).
static int automatic_owner(unsigned unavailable)
{
    unsigned available = ext_available & ~unavailable;
    // A controller socket can stay parked after an explicit directional pick.
    // The controller (wired, or through Remote Play) beats a headset only when the user opted
    // in to controller audio: game sound follows the Output, so otherwise a controller a
    // broadcast took over would silence the headset the user connected.
    // parked: enable cv_usb_audio_enabled() and restore prefs reads to select controller transports.
    const int controller = cv_usb_audio_enabled() && prefs_get("controller_audio") == 1;
    return controller && audio_clients.controller.fd >= 0 ? ROUTE_CONTROLLER
           : controller && (available & VAU_EXT_REMOTE_PLAY) ? VAU_EXT_REMOTE_PLAY
           : (available & VAU_EXT_USB) ? VAU_EXT_USB
           : (available & VAU_EXT_BT) ? VAU_EXT_BT
           : cv_usb_audio_enabled() && (available & VAU_EXT_REMOTE_PLAY) ? VAU_EXT_REMOTE_PLAY : ROUTE_APP;
}

static int picked_owner(int choice, int input, int automatic, int *fallback)
{
    // parked: choice 2 aliases TV / Controller; restore its branch only with USB audio enabled.
    if (!cv_usb_audio_enabled() && choice == 2) choice = 1;
    int owner = choice == 1 ? ROUTE_APP
                : choice == 2 ? (audio_clients.controller.fd >= 0 ? ROUTE_CONTROLLER : VAU_EXT_REMOTE_PLAY)
                : choice == 3 ? VAU_EXT_BT : VAU_EXT_USB;
    if (choice && owner == ROUTE_APP && !input && relay_call_active && relay_output_fallback) {
        int headset = relay_headset_owner();
        if (headset) {
            *fallback = 1;
            return headset;
        }
    }
    int available = owner == ROUTE_APP ? (!input || route_client_dir(owner, 1)->fd >= 0)
                    : owner == ROUTE_CONTROLLER ? audio_clients.controller.fd >= 0
                    : (ext_available & (unsigned)owner) != 0;
    if ((input ? ext_no_mic : ext_no_speaker) & (unsigned)owner)
        available = 0;
    *fallback = choice != 0 && !available;
    return choice && available ? owner : automatic;
}

static void external_select(void)
{
    mic_wanted_update();
    if (relay_client.fd >= 0) {
        relay_output_fallback = 0;
    }
    // Read prefs here, never via a prefs notification while its mutex is held.
    speaker_choice = prefs_get("speaker");
    microphone_choice = prefs_get("microphone");
    int output, input, next_output_fd, next_input_fd;
    pcm_client *next_input;
    for (;;) {
        int automatic = automatic_owner(ext_no_speaker);
        int mic_owner = automatic_owner(0);
        int automatic_input = (ext_no_mic & (unsigned)mic_owner) ? ROUTE_APP : mic_owner;
        output = picked_owner(speaker_choice, 0, automatic, &speaker_fallback);
        input = picked_owner(microphone_choice, 1, automatic_input, &microphone_fallback);
        next_input = route_client_dir(input, 1);
        if (next_input == &relay_client && next_input->mic_stale) {
            relay_discarding = 1;
            relay_read(); // Parse status, discard framed stale mic without raw alignment.
            relay_discarding = 0;
            relay_client.mic_stale = 0;
            // A partial old M frame must be discarded when its remainder arrives too.
            if (relay_parser.used && relay_parser.header[0] == 'M') relay_parser.header[0] = 0;
            continue; // Status or disconnect may have changed input availability.
        }
        if (next_input && (next_input != &audio_clients.app || !app_framed) && next_input->fd >= 0 && next_input->mic_stale) {
            // Before resuming a retained socket, discard its unselected backlog.
            client_discard(next_input);
            client_flags();
            if (next_input->fd < 0)
                continue;
            next_input->mic_stale = 0;
        }
        break;
    }
    pcm_client *next_output = route_client(output);
    next_output_fd = next_output ? next_output->fd : -1;
    next_input_fd = next_input ? next_input->fd : -1;
    if (next_input != &relay_client)
        relay_client.mic_stale = 1;
    if (next_input != &audio_clients.app)
        audio_clients.app.mic_stale = 1;
    if (next_input != &audio_clients.controller)
        audio_clients.controller.mic_stale = 1;
    pthread_mutex_lock(&ext_mu);
    if (output != output_owner || next_output_fd != output_fd) {
        output_owner = output;
        output_fd = next_output_fd;
        external_buffers_reset();
    }
    if (input != input_owner || next_input_fd != input_fd) {
        input_owner = input;
        input_fd = next_input_fd;
        client_buffers_reset();
    }
    pthread_mutex_unlock(&ext_mu);
    console_mic_select();
}

int vau_ext_acquire(vau_ext_owner owner)
{
    // parked: restore Remote Play admission only with controller USB audio enabled.
    if (!cv_usb_audio_enabled() && owner == VAU_EXT_REMOTE_PLAY) return 0;
    if (owner != VAU_EXT_BT && owner != VAU_EXT_REMOTE_PLAY && owner != VAU_EXT_USB)
        return 0;
    pthread_mutex_lock(&mu);
    ext_available |= (unsigned)owner;
    external_select();
    int selected = vau_ext_selected(owner);
    pthread_mutex_unlock(&mu);
    return selected;
}

void vau_ext_app_mic(vau_ext_owner owner, int on)
{
    if (owner != VAU_EXT_BT && owner != VAU_EXT_REMOTE_PLAY && owner != VAU_EXT_USB)
        return;
    pthread_mutex_lock(&mu);
    ext_no_mic = on ? ext_no_mic | (unsigned)owner : ext_no_mic & ~(unsigned)owner;
    external_select();
    pthread_mutex_unlock(&mu);
}

void vau_ext_app_speaker(vau_ext_owner owner, int on)
{
    if (owner != VAU_EXT_BT && owner != VAU_EXT_REMOTE_PLAY && owner != VAU_EXT_USB)
        return;
    pthread_mutex_lock(&mu);
    ext_no_speaker = on ? ext_no_speaker | (unsigned)owner : ext_no_speaker & ~(unsigned)owner;
    external_select();
    pthread_mutex_unlock(&mu);
}

void vau_ext_release(vau_ext_owner owner)
{
    if (owner != VAU_EXT_BT && owner != VAU_EXT_REMOTE_PLAY && owner != VAU_EXT_USB)
        return;
    pthread_mutex_lock(&mu);
    ext_available &= ~(unsigned)owner;
    ext_no_mic &= ~(unsigned)owner;
    ext_no_speaker &= ~(unsigned)owner;
    external_select();
    pthread_mutex_unlock(&mu);
}

int vau_ext_selected(vau_ext_owner owner)
{
    return vau_ext_selected_out(owner) || vau_ext_selected_in(owner);
}

int vau_ext_selected_out(vau_ext_owner owner)
{
    return owner != VAU_EXT_NONE && output_owner == (int)owner;
}

int vau_ext_selected_in(vau_ext_owner owner)
{
    return owner != VAU_EXT_NONE && input_owner == (int)owner;
}

int vau_ext_get(void)
{
    return (output_owner & 7) || (input_owner & 7);
}

void vau_ext_mic(vau_ext_owner owner, const int16_t *mono, size_t frames)
{
    pthread_mutex_lock(&ext_mu);
    if (owner == VAU_EXT_NONE || input_owner != (int)owner) {
        pthread_mutex_unlock(&ext_mu);
        return;
    }
    for (size_t i = 0; i < frames; i++) {
        ext_mic[(ext_mic_head + ext_mic_count) % MIC_CAP] = mono[i];
        if (ext_mic_count < MIC_CAP)
            ext_mic_count++;
        else
            ext_mic_head = (ext_mic_head + 1) % MIC_CAP; // behind: the oldest goes
    }
    pthread_mutex_unlock(&ext_mu);
}

size_t vau_ext_playback(vau_ext_owner owner, int16_t *stereo, size_t frames)
{
    pthread_mutex_lock(&ext_mu);
    size_t n = owner != VAU_EXT_NONE && output_owner == (int)owner
                   ? ds5_pcm_playback(&ext_out, stereo, frames) : 0;
    pthread_mutex_unlock(&ext_mu);
    return n;
}

int vau_app_connected(void)
{
    return app_client;
}

int vau_usb_connected(void)
{
    return usb_client;
}

int vau_controller_wanted(void)
{
    if (!cv_usb_audio_enabled()) return 0;
    pthread_mutex_lock(&mu);
    external_select();
    int want = speaker_choice == 2 || microphone_choice == 2
               || (prefs_get("controller_audio")
                   && (!speaker_choice || speaker_fallback || !microphone_choice || microphone_fallback));
    pthread_mutex_unlock(&mu);
    return want;
}

void vau_usb_release(void)
{
    pthread_mutex_lock(&mu);
    if (audio_clients.controller.fd >= 0)
        client_drop();
    pthread_mutex_unlock(&mu);
}

void vau_usb_pause(int on)
{
    pthread_mutex_lock(&mu);
    usb_paused = !!on;
    if (on && audio_clients.controller.fd >= 0)
        client_drop();
    pthread_mutex_unlock(&mu);
}

int vau_usb_blocked(void)
{
    return usb_paused || remote_play_reserved;
}

int vau_remote_play_reserve(void)
{
    pthread_mutex_lock(&mu);
    int acquired = !remote_play_reserved;
    if (acquired) {
        remote_play_reserved = 1;
        if (audio_clients.controller.fd >= 0)
            client_drop();
    }
    pthread_mutex_unlock(&mu);
    return acquired;
}

void vau_remote_play_release(int usb_joined)
{
    if (!usb_joined)
        return;
    pthread_mutex_lock(&mu);
    remote_play_reserved = 0;
    pthread_mutex_unlock(&mu);
}

int vau_remote_play_reserved(void)
{
    return remote_play_reserved;
}

static const char *route_name(int owner)
{
    return owner == ROUTE_CONTROLLER ? "controller"
           : owner == VAU_EXT_REMOTE_PLAY ? "remote_play"
           : owner == VAU_EXT_USB ? "usb_headset"
           : owner == VAU_EXT_BT ? "bluetooth" : "app";
}

void vau_routes(vau_route_status *speaker, vau_route_status *microphone)
{
    pthread_mutex_lock(&mu);
    external_select();
    *speaker = (vau_route_status){speaker_choice, route_name(output_owner), speaker_fallback};
    *microphone = (vau_route_status){microphone_choice, route_name(input_owner), microphone_fallback};
    pthread_mutex_unlock(&mu);
}

const char *vau_effective_owner(void)
{
    vau_route_status speaker, microphone;
    vau_routes(&speaker, &microphone);
    return speaker.effective;
}

// Serializes slow picker work without holding the audio engine mutex.
static pthread_mutex_t relay_pick_io = PTHREAD_MUTEX_INITIALIZER;
static void relay_pick_service(void)
{
    pthread_mutex_lock(&relay_pick_io);
    pthread_mutex_lock(&mu);
    int completing = relay_pick.completing;
    relay_pick.completing = 0;
    uint64_t token = relay_pick.preference_token;
    const char *route = !strcmp(relay_pick.result ? relay_pick.result : "", "ok")
                            ? (relay_pick.input ? "microphone" : "speaker") : NULL;
    pthread_mutex_unlock(&mu);
    if (completing && !prefs_overlay_finish(token, route) && route) {
        pthread_mutex_lock(&mu);
        relay_pick.result = "failed"; // A newer explicit preference superseded this pick.
        pthread_mutex_unlock(&mu);
    }
    pthread_mutex_unlock(&relay_pick_io);
}

int vau_relay_pick(int input)
{
    pthread_mutex_lock(&relay_pick_io);
    pthread_mutex_lock(&mu);
    if (relay_pick.pending || relay_pick.completing) {
        pthread_mutex_unlock(&mu);
        pthread_mutex_unlock(&relay_pick_io);
        return -1;
    }
    relay_pick.seq++;
    relay_pick.input = !!input;
    relay_pick.pending = 1;
    relay_pick.preference_token = 0;
    relay_pick.result = "pending";
    relay_pick.deadline = now_ms() + 90000;
    int connected = relay_client.fd >= 0;
    pthread_mutex_unlock(&mu);
    uint64_t token = prefs_overlay_preview();
    int rc = connected ? 0 : overlay_reload();
    pthread_mutex_lock(&mu);
    ++relay_pick.activation;
    relay_pick.preference_token = token;
    if (connected) relay_pick_finish(1, "already connected");
    else if (rc != 0) relay_pick_finish(0, "reload refused");
    pthread_mutex_unlock(&mu);
    pthread_mutex_unlock(&relay_pick_io);
    relay_pick_service();
    return 0;
}

void vau_relay_snapshot(vau_relay_status *status)
{
    pthread_mutex_lock(&mu);
    *status = (vau_relay_status){relay_client.fd >= 0, relay_pick.seq, relay_pick.input, relay_pick.result};
    pthread_mutex_unlock(&mu);
}
