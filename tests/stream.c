// SPDX-License-Identifier: AGPL-3.0-or-later
// Host regressions for Go Live stream lifecycle, state synchronization, pacing generation guard,
// with fake websocket, broadcast and DAVE seams (src/stream.c).
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static int freeze_media_clock;
static int test_clock_gettime(clockid_t clock, struct timespec *t)
{
    if (freeze_media_clock && clock == CLOCK_MONOTONIC) {
        *t = (struct timespec){.tv_sec = 100};
        return 0;
    }
    return clock_gettime(clock, t);
}

static void (*pace_sleep_hook)(void);
static int test_usleep(useconds_t usec)
{
    if (pace_sleep_hook)
        pace_sleep_hook();
    else {
        struct timespec ts = {.tv_sec = (time_t)(usec / 1000000u), .tv_nsec = (long)(usec % 1000000u) * 1000L};
        nanosleep(&ts, NULL);
    }
    return 0;
}

static int expect_start_rollback;
static int test_mutex_unlock(pthread_mutex_t *mu);

#define pthread_mutex_unlock test_mutex_unlock
#define clock_gettime test_clock_gettime
#define usleep test_usleep
#include "../src/stream.c"
#undef usleep
#undef clock_gettime
#undef pthread_mutex_unlock

static int test_mutex_unlock(pthread_mutex_t *mu)
{
    // A synchronous failure must roll back before the first stream unlock:
    // neither the gateway nor a concurrent start may observe want == 1.
    if (mu == &lock && expect_start_rollback)
        assert(!want);
    return pthread_mutex_unlock(mu);
}

static void set_state(const char *s, const char *why)
{
    pthread_mutex_lock(&lock);
    set_state_locked(s, why);
    pthread_mutex_unlock(&lock);
}

// All condition gates use one absolute deadline, including spurious wakeups.
static void wait_flag(pthread_cond_t *cv, pthread_mutex_t *mu, const int *flag)
{
    struct timespec deadline;
    assert(clock_gettime(CLOCK_REALTIME, &deadline) == 0);
    deadline.tv_sec += 5;
    while (!*flag)
        assert(pthread_cond_timedwait(cv, mu, &deadline) == 0);
}

// ---- stubs for log, voice, broadcast, ws/tls, and DAVE ------------------------------------

static void (*start_log_hook)(void);
void log_printf(const char *fmt, ...)
{
    if (!strcmp(fmt, "stream: asked for %s")) {
        va_list ap;
        va_start(ap, fmt);
        const char *asked_key = va_arg(ap, const char *);
        assert(asked_key != key_); // logging must own a snapshot after unlock
        va_end(ap);
        if (start_log_hook)
            start_log_hook();
    }
}

static _Atomic int fake_voice_in_call = 1;
static _Atomic int fake_voice_wanted = 1;

int voice_current(char guild_id[32], char channel_id[32], char user_id[32], char session_out[64])
{
    if (!fake_voice_in_call)
        return 0;
    snprintf(guild_id, 32, "100");
    snprintf(channel_id, 32, "200");
    snprintf(user_id, 32, "42");
    snprintf(session_out, 64, "sess-1");
    return 1;
}

int voice_wanted(void) { return fake_voice_wanted; }

enum bc_start_mode { BC_START_OK, BC_START_SYNC_ERROR, BC_START_IMMEDIATE_FAIL_WORKER };
static enum bc_start_mode fake_bc_mode = BC_START_OK;
static _Atomic int fake_bc_starts;
static _Atomic int fake_bc_stops;
static _Atomic int fake_bc_paced;
static _Atomic int fake_keyframes;
static _Atomic int check_lock_in_bc_stop;
static char fake_bc_err[128];
static pthread_t failed_capture_worker;
static void *fail_capture(void *arg)
{
    (void)arg;
    stream_stop();
    return NULL;
}

void bc_set_sink(const bc_sink *s) { (void)s; }
void bc_forget_error(void) {}
void bc_profile(int *w, int *h, int *fps) { *w = 1280; *h = 720; *fps = 30; }
int bc_paced(void) { return fake_bc_paced; }
void bc_request_keyframe(void) { fake_keyframes++; }
const char *bc_error(void) { return fake_bc_err; }

int bc_start(void)
{
    // Capture may fail immediately: the Discord request must already exist.
    assert(want);
    assert(pthread_mutex_trylock(&lock) == EBUSY);
    fake_bc_starts++;
    if (fake_bc_mode == BC_START_SYNC_ERROR) {
        snprintf(fake_bc_err, sizeof fake_bc_err, "Go Live is stopping, try again.");
        return -1;
    }
    if (fake_bc_mode == BC_START_IMMEDIATE_FAIL_WORKER) {
        assert(pthread_create(&failed_capture_worker, NULL, fail_capture, NULL) == 0);
        return 0;
    }
    return 0;
}

void bc_stop(void)
{
    if (check_lock_in_bc_stop) {
        int tr = pthread_mutex_trylock(&lock);
        assert(tr == EBUSY);
    }
    fake_bc_stops++;
}

static pthread_mutex_t ws_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ws_cv = PTHREAD_COND_INITIALIZER;
static int fake_ws_open_gate;
static int fake_ws_entered;
static int fake_ws_release;
static int fake_ws_open_rc = -1;
static char ws_sent_text[16][256];
static int ws_sent_count;

static tls_cancel_fn fake_ws_cancel;
static void *fake_ws_cancel_ctx;
static int fake_ws_cancelled_on_exit;

int ws_open(ws_conn *ws, const char *url)
{
    (void)ws;
    (void)url;
    pthread_mutex_lock(&ws_mu);
    if (fake_ws_open_gate) {
        fake_ws_entered = 1;
        pthread_cond_broadcast(&ws_cv);
        wait_flag(&ws_cv, &ws_mu, &fake_ws_release);
    }
    int rc = fake_ws_open_rc;
    pthread_mutex_unlock(&ws_mu);
    return rc;
}

int ws_open_cancel(ws_conn *ws, const char *url, tls_cancel_fn cancel, void *ctx)
{
    pthread_mutex_lock(&ws_mu);
    fake_ws_cancel = cancel;
    fake_ws_cancel_ctx = ctx;
    fake_ws_cancelled_on_exit = 0;
    pthread_mutex_unlock(&ws_mu);
    int rc = ws_open(ws, url);
    if (cancel && cancel(ctx))
        fake_ws_cancelled_on_exit = 1;
    return rc;
}

int ws_send(ws_conn *ws, int opcode, const void *data, size_t len)
{
    (void)ws;
    if (opcode == WS_TEXT && ws_sent_count < 16) {
        size_t n = len < sizeof ws_sent_text[0] - 1 ? len : sizeof ws_sent_text[0] - 1;
        memcpy(ws_sent_text[ws_sent_count], data, n);
        ws_sent_text[ws_sent_count][n] = 0;
        ws_sent_count++;
    }
    return 0;
}

int ws_recv(ws_conn *ws, int timeout_ms)
{
    (void)ws;
    (void)timeout_ms;
    return -1;
}

void ws_close(ws_conn *ws, uint16_t code)
{
    (void)ws;
    (void)code;
}

void tls_close(tls_conn *c) { (void)c; }

struct DAVESessionHandle_s {
    int epoch;
};
struct DAVEEncryptorHandle_s {
    int epoch;
    int sets;
};
static struct DAVECommitResultHandle_s { int failed; } commit_ok = {0}, commit_bad = {1};
static struct DAVEWelcomeResultHandle_s { int unused; } welcome_ok = {0};
static int fake_proposals_reply;
static int fake_commit_fail, fake_commit_ignored;

uint16_t daveMaxSupportedProtocolVersion(void) { return 1; }
void daveFree(void *ptr) { free(ptr); }

DAVESessionHandle daveSessionCreate(void *context, const char *authSessionId, DAVEMLSFailureCallback callback,
                                    void *userData)
{
    (void)context; (void)authSessionId; (void)callback; (void)userData;
    return calloc(1, sizeof(struct DAVESessionHandle_s));
}
void daveSessionDestroy(DAVESessionHandle session) { free(session); }
void daveSessionInit(DAVESessionHandle session, uint16_t version, uint64_t groupId, const char *selfUserId)
{
    (void)version; (void)groupId; (void)selfUserId;
    if (session)
        session->epoch = 0;
}
void daveSessionSetExternalSender(DAVESessionHandle session, const uint8_t *externalSender, size_t length)
{
    (void)session; (void)externalSender; (void)length;
}
void daveSessionProcessProposals(DAVESessionHandle session, const uint8_t *proposals, size_t length,
                                 const char **recognizedUserIds, size_t recognizedUserIdsLength,
                                 uint8_t **commitWelcomeBytes, size_t *commitWelcomeBytesLength)
{
    (void)session; (void)proposals; (void)length; (void)recognizedUserIds; (void)recognizedUserIdsLength;
    if (fake_proposals_reply) {
        *commitWelcomeBytes = malloc(4);
        assert(*commitWelcomeBytes);
        memset(*commitWelcomeBytes, 0xaa, 4);
        *commitWelcomeBytesLength = 4;
    } else {
        *commitWelcomeBytes = NULL;
        *commitWelcomeBytesLength = 0;
    }
}
DAVECommitResultHandle daveSessionProcessCommit(DAVESessionHandle session, const uint8_t *commit, size_t length)
{
    (void)commit; (void)length;
    if (fake_commit_fail)
        return &commit_bad;
    if (session)
        session->epoch++;
    return &commit_ok;
}
DAVEWelcomeResultHandle daveSessionProcessWelcome(DAVESessionHandle session, const uint8_t *welcome, size_t length,
                                                  const char **recognizedUserIds, size_t recognizedUserIdsLength)
{
    (void)welcome; (void)length; (void)recognizedUserIds; (void)recognizedUserIdsLength;
    if (fake_commit_fail)
        return NULL;
    if (session)
        session->epoch++;
    return &welcome_ok;
}
void daveSessionGetMarshalledKeyPackage(DAVESessionHandle session, uint8_t **keyPackage, size_t *length)
{
    (void)session;
    *keyPackage = malloc(4);
    assert(*keyPackage);
    memset(*keyPackage, 0x55, 4);
    *length = 4;
}
DAVEKeyRatchetHandle daveSessionGetKeyRatchet(DAVESessionHandle session, const char *userId)
{
    (void)userId;
    if (!session || session->epoch <= 0)
        return NULL;
    return (DAVEKeyRatchetHandle)(uintptr_t)(unsigned)session->epoch;
}
void daveKeyRatchetDestroy(DAVEKeyRatchetHandle keyRatchet) { (void)keyRatchet; }
bool daveCommitResultIsFailed(DAVECommitResultHandle commitResult) { return !commitResult || commitResult->failed; }
bool daveCommitResultIsIgnored(DAVECommitResultHandle r) { return r && fake_commit_ignored; }
void daveCommitResultDestroy(DAVECommitResultHandle commitResult) { (void)commitResult; }
void daveWelcomeResultDestroy(DAVEWelcomeResultHandle welcomeResult) { (void)welcomeResult; }

DAVEEncryptorHandle daveEncryptorCreate(void) { return calloc(1, sizeof(struct DAVEEncryptorHandle_s)); }
void daveEncryptorDestroy(DAVEEncryptorHandle encryptor) { free(encryptor); }
void daveEncryptorAssignSsrcToCodec(DAVEEncryptorHandle encryptor, uint32_t ssrc, DAVECodec codecType)
{
    (void)encryptor; (void)ssrc; (void)codecType;
}
size_t daveEncryptorGetMaxCiphertextByteSize(DAVEEncryptorHandle encryptor, DAVEMediaType mediaType, size_t frameSize)
{
    (void)encryptor; (void)mediaType;
    return frameSize + 16;
}
void daveEncryptorSetKeyRatchet(DAVEEncryptorHandle encryptor, DAVEKeyRatchetHandle keyRatchet)
{
    if (encryptor) {
        encryptor->epoch = (int)(uintptr_t)keyRatchet;
        encryptor->sets++;
    }
}
bool daveEncryptorHasKeyRatchet(DAVEEncryptorHandle encryptor) { return encryptor && encryptor->epoch > 0; }
void daveEncryptorSetPassthroughMode(DAVEEncryptorHandle encryptor, bool passthroughMode)
{
    (void)encryptor; (void)passthroughMode;
}
DAVEEncryptorResultCode daveEncryptorEncrypt(DAVEEncryptorHandle encryptor, DAVEMediaType mediaType, uint32_t ssrc,
                                             const uint8_t *frame, size_t frameLength, uint8_t *encryptedFrame,
                                             size_t encryptedFrameCapacity, size_t *bytesWritten)
{
    (void)mediaType; (void)ssrc;
    if (!encryptor || encryptor->epoch <= 0 || frameLength > encryptedFrameCapacity)
        return DAVE_ENCRYPTOR_RESULT_CODE_ENCRYPTION_FAILURE;
    memcpy(encryptedFrame, frame, frameLength);
    *bytesWritten = frameLength;
    return DAVE_ENCRYPTOR_RESULT_CODE_SUCCESS;
}

// ---- helpers ------------------------------------------------------------------------------

static int drain_gw_ops(int ops[8])
{
    int n = 0;
    cJSON *m;
    while ((m = stream_take_gateway()) != NULL) {
        if (n < 8)
            ops[n++] = (int)num(m, "op");
        cJSON_Delete(m);
    }
    return n;
}

static void wait_not_running(void)
{
    for (int i = 0; i < 400; i++) {
        pthread_mutex_lock(&lock);
        int r = running;
        pthread_mutex_unlock(&lock);
        if (!r) {
            struct timespec settle = {.tv_nsec = 10000000L};
            nanosleep(&settle, NULL); // let the detached stream thread reach free(c) before LSan exit
            return;
        }
        struct timespec ts = {.tv_nsec = 5000000L};
        nanosleep(&ts, NULL);
    }
    assert(0 && "timed out waiting for stream thread to finish");
}

static void dispatch_json(const char *type, const char *json)
{
    cJSON *d = cJSON_Parse(json);
    assert(d);
    stream_on_dispatch(type, d);
    cJSON_Delete(d);
}

// ---- R1-4: synchronized status getters & stream-first Go Live start -----------------------

static _Atomic int reader_stop;
static void *status_reader(void *arg)
{
    (void)arg;
    while (!reader_stop) {
        const char *st = stream_state();
        assert(strcmp(st, "off") == 0 || strcmp(st, "starting") == 0 || strcmp(st, "live") == 0 ||
               strcmp(st, "error") == 0);
        const char *err = stream_error();
        assert(err != NULL);
        int v = stream_viewers();
        assert(v >= 0);
    }
    return NULL;
}

static void test_r1_4_golive_and_getters(void)
{
    // 1. State and error snapshots must not mutate when writers update global buffers.
    set_state("starting", "First stream error");
    const char *st1 = stream_state();
    const char *err1 = stream_error();
    assert(strcmp(st1, "starting") == 0);
    assert(strcmp(err1, "First stream error") == 0);
    set_state("error", "Second stream error");
    assert(strcmp(st1, "starting") == 0);
    assert(strcmp(err1, "First stream error") == 0);
    assert(strcmp(stream_state(), "error") == 0);
    assert(strcmp(stream_error(), "Second stream error") == 0);
    stream_forget_error();
    assert(strcmp(stream_state(), "off") == 0 && strcmp(stream_error(), "") == 0);

    // 2. Concurrent readers and writers under lock (TSan coverage).
    fake_voice_in_call = 1;
    assert(stream_start() == 0);
    reader_stop = 0;
    pthread_t th;
    assert(pthread_create(&th, NULL, status_reader, NULL) == 0);
    for (int i = 0; i < 200; i++) {
        set_state(i & 1 ? "live" : "starting", i & 1 ? "" : "transient");
        dispatch_json("STREAM_UPDATE", i & 1 ? "{\"stream_key\":\"guild:100:200:42\",\"viewer_ids\":[\"1\",\"2\"]}"
                                             : "{\"stream_key\":\"guild:100:200:42\",\"viewer_ids\":[\"1\"]}");
    }
    reader_stop = 1;
    pthread_join(th, NULL);
    assert(stream_viewers() == 2);
    stream_stop();
    stream_forget_gateway();

    // 3. Immediate broadcast failure during bc_start() must cancel the stream (stream starts first).
    fake_bc_mode = BC_START_IMMEDIATE_FAIL_WORKER;
    fake_bc_stops = 0;
    const char *why = NULL;
    assert(stream_golive(1, &why) == 0);
    pthread_join(failed_capture_worker, NULL);
    assert(strcmp(stream_state(), "off") == 0);
    int ops[8];
    int n = drain_gw_ops(ops);
    assert(n == 0); // unsent create/paused/delete coalesce

    // 4. Synchronous bc_start() error unwinds stream_start() and returns bc_error().
    fake_bc_mode = BC_START_SYNC_ERROR;
    why = NULL;
    expect_start_rollback = 1;
    assert(stream_golive(1, &why) == -1);
    expect_start_rollback = 0;
    assert(why && strcmp(why, "Go Live is stopping, try again.") == 0);
    assert(strcmp(stream_state(), "off") == 0);
    n = drain_gw_ops(ops);
    assert(n == 0);

    // A stopped old connection still owns running during a rejected restart.
    pthread_mutex_lock(&lock);
    running = 1;
    pthread_mutex_unlock(&lock);
    assert(stream_golive(1, &why) == -1);
    assert(!want && running && !strcmp(stream_state(), "off"));
    pthread_mutex_lock(&lock);
    running = 0;
    pthread_mutex_unlock(&lock);
    drain_gw_ops(ops);

    // 5. Not in a call fails before starting broadcast.
    fake_bc_mode = BC_START_OK;
    fake_voice_in_call = 0;
    fake_bc_starts = 0;
    why = NULL;
    assert(stream_golive(1, &why) == -1);
    assert(why && strcmp(why, "Join a call first.") == 0);
    assert(fake_bc_starts == 0);
    stream_forget_error();
    fake_voice_in_call = 1;
}

static void test_failed_starts_without_gateway_drain(void)
{
    stream_forget_gateway();
    fake_bc_mode = BC_START_SYNC_ERROR;
    const char *why = NULL;
    for (int i = 0; i < 2; i++) {
        assert(stream_golive(1, &why) == -1);
        assert(why && !strcmp(why, "Go Live is stopping, try again."));
        assert(!strcmp(stream_state(), "off"));
    }
    // Without coalescing: [18, 22, 19, 18], with the last delete dropped.
    int ops[8];
    assert(drain_gw_ops(ops) == 0);

    // Once create has left the queue, delete must reach Discord, even if paused
    // is still unsent. Repeated attempts must retain that pending delete.
    assert(stream_start() == 0);
    cJSON *m = stream_take_gateway();
    assert(m && num(m, "op") == 18);
    cJSON_Delete(m);
    stream_stop();
    for (int i = 0; i < 2; i++)
        assert(stream_golive(1, &why) == -1);
    int n = drain_gw_ops(ops);
    assert(n == 1 && ops[0] == 19);

    // Fully drained startup still needs its delete, with no coalescing.
    assert(stream_start() == 0);
    n = drain_gw_ops(ops);
    assert(n == 2 && ops[0] == 18 && ops[1] == 22);
    stream_stop();
    n = drain_gw_ops(ops);
    assert(n == 1 && ops[0] == 19);
    fake_bc_mode = BC_START_OK;
}

static void replace_stream_at_start(void)
{
    start_log_hook = NULL;
    assert(stream_golive(0, NULL) == 0);
    assert(stream_golive(1, NULL) == 0);
}

// ---- R7-7: generation-safe teardown (set_state + bc_stop under lock) ----------------------

static void test_r7_7_generation_teardown(void)
{
    fake_voice_in_call = 1;
    fake_voice_wanted = 1;
    fake_bc_mode = BC_START_OK;
    fake_ws_open_gate = 0;
    fake_ws_open_rc = -1;

    // 1. stream_main teardown must hold lock across state update and bc_stop().
    check_lock_in_bc_stop = 1;
    fake_bc_stops = 0;
    assert(stream_start() == 0);
    dispatch_json("STREAM_CREATE", "{\"stream_key\":\"guild:100:200:42\",\"rtc_server_id\":\"1000\"}");
    dispatch_json("STREAM_SERVER_UPDATE",
                  "{\"stream_key\":\"guild:100:200:42\",\"endpoint\":\"example.invalid\",\"token\":\"tok\"}");
    wait_not_running();
    assert(fake_bc_stops == 1);
    assert(strcmp(stream_state(), "error") == 0);
    assert(strcmp(stream_error(), "Lost Discord's stream server.") == 0);
    stream_forget_gateway();

    // 2. STREAM_DELETE without a running connection also holds lock across set_state + bc_stop().
    fake_bc_stops = 0;
    assert(stream_start() == 0);
    dispatch_json("STREAM_CREATE", "{\"stream_key\":\"guild:100:200:42\",\"rtc_server_id\":\"1000\"}");
    dispatch_json("STREAM_DELETE", "{\"stream_key\":\"guild:100:200:42\",\"reason\":\"ended\"}");
    assert(fake_bc_stops == 1);
    assert(strcmp(stream_state(), "off") == 0);
    int ops[8];
    assert(drain_gw_ops(ops) == 0); // STREAM_DELETE cancels the unsent [18, 22]
    // A subsequent failed start cannot expose the deleted stream's old create.
    fake_bc_mode = BC_START_SYNC_ERROR;
    assert(stream_golive(1, NULL) == -1);
    assert(drain_gw_ops(ops) == 0);
    fake_bc_mode = BC_START_OK;

    // If create was sent, the remote delete still cancels the remaining paused op.
    assert(stream_start() == 0);
    cJSON *sent_create = stream_take_gateway();
    assert(sent_create && num(sent_create, "op") == 18);
    cJSON_Delete(sent_create);
    dispatch_json("STREAM_CREATE", "{\"stream_key\":\"guild:100:200:42\",\"rtc_server_id\":\"1000\"}");
    dispatch_json("STREAM_DELETE", "{\"stream_key\":\"guild:100:200:42\"}");
    assert(drain_gw_ops(ops) == 0);

    // A remote delete cancels a newer unsent pair, preserving an older queued delete.
    assert(stream_start() == 0);
    cJSON *m = stream_take_gateway();
    assert(m && num(m, "op") == 18);
    cJSON_Delete(m);
    stream_stop(); // retain op 19 for the sent create
    assert(stream_start() == 0);
    dispatch_json("STREAM_CREATE", "{\"stream_key\":\"guild:100:200:42\",\"rtc_server_id\":\"1000\"}");
    dispatch_json("STREAM_DELETE", "{\"stream_key\":\"guild:100:200:42\"}");
    assert(drain_gw_ops(ops) == 1 && ops[0] == 19);
    check_lock_in_bc_stop = 0;

    // 3. Stale generation exiting after a newer generation starts must not clobber state or stop bc.
    pthread_mutex_lock(&ws_mu);
    fake_ws_open_gate = 1;
    fake_ws_entered = 0;
    fake_ws_release = 0;
    pthread_mutex_unlock(&ws_mu);

    assert(stream_start() == 0);
    dispatch_json("STREAM_CREATE", "{\"stream_key\":\"guild:100:200:42\",\"rtc_server_id\":\"1000\"}");
    dispatch_json("STREAM_SERVER_UPDATE",
                  "{\"stream_key\":\"guild:100:200:42\",\"endpoint\":\"example.invalid\",\"token\":\"tok\"}");
    pthread_mutex_lock(&ws_mu);
    wait_flag(&ws_cv, &ws_mu, &fake_ws_entered);
    pthread_mutex_unlock(&ws_mu);

    stream_stop();
    assert(stream_start() == 0); // generation 2
    assert(strcmp(stream_state(), "starting") == 0);
    fake_bc_stops = 0;

    pthread_mutex_lock(&ws_mu);
    fake_ws_release = 1;
    pthread_cond_broadcast(&ws_cv);
    pthread_mutex_unlock(&ws_mu);
    wait_not_running();

    assert(fake_bc_stops == 0);
    assert(strcmp(stream_state(), "starting") == 0);
    assert(strcmp(stream_error(), "") == 0);

    stream_stop();
    stream_forget_gateway();
    fake_ws_open_gate = 0;

    // 4. Logging happens after capture startup and unlock, so a replacement
    // from the logger sees a fully committed start and starts its own capture.
    fake_bc_starts = fake_bc_stops = 0;
    start_log_hook = replace_stream_at_start;
    assert(stream_golive(1, NULL) == 0);
    assert(fake_bc_starts == 2 && fake_bc_stops == 1);
    assert(!strcmp(stream_state(), "starting"));
    assert(stream_golive(0, NULL) == 0);
    stream_forget_gateway();
}

// ---- R1-17: paced sender rejects reused connection address across unlock ------------------

static conn *reuse_conn;
static int reuse_hook_fired;

static void reuse_conn_during_pace(void)
{
    if (reuse_hook_fired)
        return;
    reuse_hook_fired = 1;
    pthread_mutex_lock(&mlock);
    // Simulate c1 ending and allocator returning the exact same address for replacement c2.
    reuse_conn->video_ssrc = 0x22222222u;
    reuse_conn->seq_v = 100;
    reuse_conn->sent_packets = 0;
    reuse_conn->sent_frames = 0;
    reuse_conn->media_ok = 1;
    media = reuse_conn;
    media_id = ++next_media_id;
    pthread_mutex_unlock(&mlock);
}

static void test_r1_17_pacing_generation(void)
{
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0);
    conn *c = calloc(1, sizeof *c);
    assert(c);
    c->udp = sv[0];
    c->video_ssrc = 0x11111111u;
    c->media_ok = 1;
    c->dave_version = 0;
    c->t0 = mono_ms();

    pthread_mutex_lock(&mlock);
    media = c;
    media_id = ++next_media_id;
    pthread_mutex_unlock(&mlock);

    // One large IDR NAL (> PACE_BATCH * RTP_MTU) so emit_video unlocks mlock to pace.
    static uint8_t idr[4 + 16000];
    idr[0] = 0; idr[1] = 0; idr[2] = 0; idr[3] = 1;
    idr[4] = 0x65;
    memset(idr + 5, 0x33, sizeof idr - 5);

    fake_bc_paced = 1;
    reuse_conn = c;
    reuse_hook_fired = 0;
    pace_sleep_hook = reuse_conn_during_pace;
    freeze_media_clock = 1; // a second pacing batch must sleep, regardless of host load
    on_video(idr, sizeof idr, 1);
    freeze_media_clock = 0;
    pace_sleep_hook = NULL;
    fake_bc_paced = 0;

    assert(reuse_hook_fired == 1);
    assert(c->sent_packets == 0);
    assert(c->sent_frames == 0);
    assert(c->seq_v == 100);

    // RTX also releases mlock after a batch. Keep the cache populated at the same
    // address so a pointer-only guard would transmit packet nine on the replacement.
    uint16_t nacks[PACE_BATCH + 1];
    const uint8_t payload[] = {0x41, 0x80};
    c->rtx_ssrc = 33;
    c->rtx_window_ms = mono_ms();
    c->rtx_window_video = 100;
    for (unsigned i = 0; i < PACE_BATCH + 1; i++) {
        nacks[i] = (uint16_t)i;
        assert(voice_rtx_store(&c->rtx, nacks[i], 1, 0, payload, sizeof payload));
    }
    reuse_hook_fired = 0;
    pace_sleep_hook = reuse_conn_during_pace;
    retransmit(c, nacks, PACE_BATCH + 1);
    pace_sleep_hook = NULL;
    assert(reuse_hook_fired && c->sent_packets == 0);
    assert(c->seq_rtx == PACE_BATCH);

    pthread_mutex_lock(&mlock);
    media = NULL;
    media_id = 0;
    pthread_mutex_unlock(&mlock);
    close(sv[0]);
    close(sv[1]);
    free(c);
}

// R14-12: stream_main passes a cancel predicate to ws_open_cancel that becomes
// true on stream_stop(), and stream_wait_stopped() waits until stream_main exits.
static void test_r14_12_stream_cancel_and_wait(void)
{
    fake_voice_in_call = 1;
    fake_voice_wanted = 1;
    fake_bc_mode = BC_START_OK;
    check_lock_in_bc_stop = 0;
    stream_forget_gateway();
    fake_ws_open_gate = 1;
    fake_ws_entered = 0;
    fake_ws_release = 0;
    fake_ws_open_rc = -1;
    assert(stream_start() == 0);
    dispatch_json("STREAM_CREATE", "{\"stream_key\":\"guild:100:200:42\",\"rtc_server_id\":\"999\"}");
    dispatch_json("STREAM_SERVER_UPDATE",
                  "{\"stream_key\":\"guild:100:200:42\",\"endpoint\":\"127.0.0.1:1\",\"token\":\"tok\"}");
    pthread_mutex_lock(&ws_mu);
    wait_flag(&ws_cv, &ws_mu, &fake_ws_entered);
    tls_cancel_fn cancel = fake_ws_cancel;
    void *ctx = fake_ws_cancel_ctx;
    pthread_mutex_unlock(&ws_mu);
    assert(cancel && !cancel(ctx));
    stream_stop();
    assert(cancel(ctx)); // cancel predicate fires immediately on stop
    assert(stream_wait_stopped(20) == -1); // still running while gated
    pthread_mutex_lock(&ws_mu);
    fake_ws_release = 1;
    pthread_cond_broadcast(&ws_cv);
    pthread_mutex_unlock(&ws_mu);
    assert(stream_wait_stopped(2000) == 0); // drained cleanly once thread exits
    assert(fake_ws_cancelled_on_exit == 1);
    fake_ws_open_gate = 0;
    stream_forget_gateway();
}

// R13-2: commit and welcome failures share a three-request budget per group.
static void assert_readd_messages(int expected)
{
    assert(ws_sent_count == expected);
    for (int i = 0; i < ws_sent_count; i++) {
        cJSON *m = cJSON_Parse(ws_sent_text[i]);
        assert(m && num(m, "op") == 31);
        assert(num(cJSON_GetObjectItem(m, "d"), "transition_id") == 7);
        cJSON_Delete(m);
    }
}

static void test_r13_2_bounded_readds(void)
{
    for (int code = 29; code <= 30; code++) {
        conn *c = calloc(1, sizeof *c);
        assert(c);
        strcpy(c->server_id, "1000");
        strcpy(c->user_id, "42");
        dave_start(c, 1);
        assert(c->dave);
        uint8_t frame[] = {0, 1, (uint8_t)code, 0, 7};
        ws_sent_count = 0;
        fake_commit_fail = 1;
        for (int i = 0; i < 32; i++) {
            frame[2] = (uint8_t)(29 + i % 2);
            on_binary(c, frame, sizeof frame);
        }
        assert_readd_messages(3);
        assert(c->readds == 3 && !c->dave_ready);

        // As voice.c: an ignored commit is acknowledged (op 23) and readies media, but does not
        // replenish the re-add budget.
        fake_commit_fail = 0;fake_commit_ignored = 1;
        frame[2] = 29;
        on_binary(c, frame, sizeof frame);
        assert(c->readds == 3 && c->dave_ready);
        assert(ws_sent_count == 4);
        cJSON *ack = cJSON_Parse(ws_sent_text[3]);
        assert(ack && num(ack, "op") == 23 && num(cJSON_GetObjectItem(ack, "d"), "transition_id") == 7);
        cJSON_Delete(ack);
        ws_sent_count = 3;c->dave_ready = 0;
        fake_commit_ignored = 0;

        // Either successful commit or welcome restores the budget.
        frame[2] = (uint8_t)code;
        frame[3] = frame[4] = 0; // immediate transition, no op 23
        fake_commit_fail = 0;
        on_binary(c, frame, sizeof frame);
        assert(c->readds == 0 && c->dave_ready);
        frame[4] = 7;
        ws_sent_count = 0;
        fake_commit_fail = 1;
        for (int i = 0; i < 8; i++)
            on_binary(c, frame, sizeof frame);
        assert_readd_messages(3);
        assert(c->readds == 3);

        // Only epoch 1 forms a new group, matching voice's reset behavior.
        assert(!on_text(c, "{\"op\":24,\"d\":{\"epoch\":2,\"protocol_version\":1}}"));
        assert(c->readds == 3);
        assert(!on_text(c, "{\"op\":24,\"d\":{\"epoch\":1,\"protocol_version\":1}}"));
        assert(c->readds == 0 && !c->dave_ready);
        ws_sent_count = 0;
        on_binary(c, frame, sizeof frame);
        assert_readd_messages(1);
        assert(c->readds == 1);

        // A locally formed group from proposals resets the same budget.
        frame[2] = 27;
        fake_proposals_reply = 1;
        on_binary(c, frame, sizeof frame);
        assert(c->readds == 0 && c->dave_ready);
        fake_proposals_reply = fake_commit_fail = 0;
        daveSessionDestroy(c->dave);
        free(c);
    }
    ws_sent_count = 0;
}

// Remote Play enqueues without taking mlock; overflow drops the oldest AU and
// prediction resumes only from an IDR newer than the loss. No device or timing sleeps.
static void test_remote_video_queue(void)
{
    const uint8_t ps[] = {0, 0, 0, 1, 0x67, 0x42, 0, 0, 0, 1, 0x68, 0x11};
    const uint8_t p[] = {0, 0, 0, 1, 0x41, 0x22};
    const uint8_t idr[] = {0, 0, 0, 1, 0x65, 0x33};
    fake_bc_paced = 0;
    on_video(ps, sizeof ps, 0); // before stream_main/worker startup
    assert(video_ps_len == sizeof ps && !memcmp(video_ps, ps, sizeof ps));
    assert(!video_active);

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0);
    conn *c = calloc(1, sizeof *c);
    assert(c);
    c->udp = sv[0];
    c->media_ok = 1;
    c->video_ssrc = 123;
    pthread_mutex_lock(&mlock);
    media = c;
    media_id = ++next_media_id;
    // Holding mlock proves the callback never enters the sending/encryption lock.
    video_id = media_id;
    video_active = 1;
    video_head = video_count = video_dropped = 0;
    video_seq = video_loss_seq = 0;
    const int requested = fake_keyframes;
    freeze_media_clock = 1;
    for (unsigned j = 0; j < VIDEO_QUEUE_CAP + 1; j++)
        on_video(p, sizeof p, 0);
    freeze_media_clock = 0;
    assert(video_count == VIDEO_QUEUE_CAP && video_dropped == 1);
    assert(video_queue[video_head].seq == 2 && video_loss_seq == 1);
    assert(video_queue[video_head].arrived_us == 100000000);
    assert(fake_keyframes == requested + 1);
    pthread_mutex_unlock(&mlock);

    unsigned dropped = video_dropped;
    video_dropped = 0;
    while (video_count) {
        struct queued_video f = video_queue[video_head];
        video_head = (video_head + 1) % VIDEO_QUEUE_CAP;
        video_count--;
        process_video(f.au, f.n, f.arrived_us, f.id, f.seq, video_loss_seq, dropped);
        dropped = 0;
        free(f.au);
    }
    assert(c->need_idr && c->dropped == 1 && !c->sent_frames);
    // An already-popped IDR preceding the loss must not clear recovery state.
    process_video(idr, sizeof idr, 100000000, media_id, 1, video_loss_seq, 0);
    assert(c->need_idr && !c->sent_frames);
    // Keep the original arrival timestamp, even though sending happens much later.
    process_video(idr, sizeof idr, 100033333, media_id, ++video_seq, video_loss_seq, 0);
    assert(!c->need_idr && c->sent_frames == 1);
    assert(c->last_in_us == 100033333 && c->last_ts_us == 100033333);
    process_video(ps, sizeof ps, 100066666, media_id, 0, 0, 0);
    process_video(p, sizeof p, 100066666, media_id, ++video_seq, video_loss_seq, 0);
    assert(!c->need_idr && c->sent_frames == 2); // PS replay must not reset the loss boundary
    process_video(p, sizeof p, 100066666, media_id + 1, ++video_seq, video_loss_seq, 0);
    assert(c->sent_frames == 2); // stale generation cannot reach a replacement
    // Allocation failure can lose a newer AU before an older queued AU is evicted.
    video_lost(100);
    video_lost(99);
    assert(video_loss_seq == 100 && video_dropped == 2);
    video_dropped = 0;

    // Stop joins the idle worker; no detached sender survives teardown.
    pthread_t thread;
    assert(pthread_create(&thread, NULL, video_main, NULL) == 0);
    assert(video_stop(thread) == 0);
    assert(!video_active && !video_count);
    pthread_mutex_lock(&mlock);
    media = NULL;
    media_id = 0;
    pthread_mutex_unlock(&mlock);
    close(sv[0]);
    close(sv[1]);
    free(c);
}

int main(void)
{
    test_r1_4_golive_and_getters();
    test_failed_starts_without_gateway_drain();
    test_r7_7_generation_teardown();
    test_r1_17_pacing_generation();
    test_remote_video_queue();
    test_r14_12_stream_cancel_and_wait();
    test_r13_2_bounded_readds();
    printf("PASS: stream-test (R1-4, R7-7, R1-17, R14-12, R13-2, Remote Play queue)\n");
    return 0;
}
