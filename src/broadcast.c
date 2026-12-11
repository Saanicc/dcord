// SPDX-License-Identifier: AGPL-3.0-or-later
// Broadcast (broadcast.h), two backends behind one API (prefs golive_method: 0 hardware
// encoder, 1 Remote Play). Phase 1 enables Remote Play only when a paired managed dummy
// user (CONSOLE_DUMMY_NAME) is selected; otherwise it falls back to the hardware encoder.
//
// Wireless (capture_bc.c): the picture from the capture helper payload, the sound from the
// core's own game-audio capture. No pairing, no controller takeover.
//
// Remote Play: the order matters: the core takes the USB DualSense from
// the system only once the Remote Play session is connected (the session's virtual
// pad is then the user's controller), and gives it back as soon as the session ends,
// so the user is never left without a controller. Afterwards the user presses PS to
// reconnect it to the console.
//
// Remote Play: vendored chiaki-ng (third_party/README.md), paired with the console itself
// per console user (rp_pair.c). Going live as the user on screen takes the USB controller
// over; as another console user it leaves the controller alone. USB:
// tools/ds5-usb-bridge/ds5_usb.c.
#include "broadcast.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "capture_bc.h"
#include "capture_proto.h"
#include "chat.h"
#include "console_user.h"
#include "controller_voice.h"
#include "log.h"
#include "notify.h"
#include "prefs.h"
#include "headset_volume.h"
#include "rp_pair.h"
#include "stream.h"
#include "voice.h"
#ifdef __PROSPERO__
#include "ds5_usb.h"
#include "ds5_usb_owner.h"
#endif

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static char state[16] = "off", error[160];
static _Atomic(const bc_sink *) sink;

static void set_state(const char *s, const char *why)
{
    pthread_mutex_lock(&lock);
    snprintf(state, sizeof state, "%s", s);
    if (why)
        snprintf(error, sizeof error, "%s", why);
    pthread_mutex_unlock(&lock);
}

const char *bc_state(void)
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

const char *bc_error(void)
{
    static _Thread_local char out[sizeof error];
    pthread_mutex_lock(&lock);
    memcpy(out, error, sizeof out);
    out[sizeof out - 1] = 0;
    pthread_mutex_unlock(&lock);
    return out;
}

// A call was joined or left: an earlier Go Live error no longer applies.
void bc_forget_error(void)
{
    pthread_mutex_lock(&lock);
    if (strcmp(state, "error") == 0) {
        snprintf(state, sizeof state, "off");
        error[0] = 0;
    }
    pthread_mutex_unlock(&lock);
}

void bc_set_sink(const bc_sink *s)
{
    sink = s;
}

// The prefs' golive_quality picks one; a broadcast keeps the one it started with.
static const struct {
    int w, h, fps;
} profiles[] = {{1280, 720, 30}, {1280, 720, 60}, {1920, 1080, 30}, {1920, 1080, 60}};
static _Atomic int profile;

// Both encoders take this once at stream start. Auto follows the account's Discord limits.
// prefs golive_bitrate n > 0 is
// n + 1 Mbit/s, kept within what stream.c tells Discord (max_bitrate: 10 at 720p, 20 at 1080p).
static const int recommended_mbps[] = {4, 6, 6, 8};
static int bitrate_for(int prof)
{
    static const int nitro_mbps[] = {6, 8, 9, 9};
    const int custom = prefs_get("golive_bitrate");
    const int premium = chat_premium_type();
    const int nitro = premium == 1 || premium == 2;
    const int cap = profiles[prof].h >= 1080 ? 20 : 10;
    int mbps = custom > 0 ? custom + 1 : nitro ? nitro_mbps[prof] :
        (recommended_mbps[prof] < 4 ? recommended_mbps[prof] : 4);
    mbps = mbps > cap ? cap : mbps;
    LOG("broadcast: bitrate %d bit/s (%s)", mbps * 1000000,
        custom > 0 ? "manual" : nitro ? "auto Nitro" : "auto no Nitro");
    return mbps * 1000000;
}

enum { WIRELESS = 1, REMOTE_PLAY = 2 };
static _Atomic int backend; // of the running (or last) Go Live
static _Atomic int running_now; // a Go Live is running: bc_profile reads the encoder's own numbers
static _Atomic int32_t rp_target_uid = -1; // approved Remote Play target uid for the active run
static _Atomic int rp_target_dummy; // 1 when the active run was approved for dummy transport
static _Atomic int dummy_session; // 1 while a dummy Remote Play session is connected/live
#define DUMMY_HINT "If your controller stops responding, press the PS button and choose your account."

void bc_profile(int *w, int *h, int *fps)
{
    if (running_now && backend == WIRELESS && capture_actual_profile(w, h, fps))
        return;
    // Not live: the quality the next Go Live will use (the overlay's call page shows it).
    int p = running_now ? profile : prefs_get("golive_quality");
    p = p < 0 ? 0 : p > 3 ? 3 : p;
    *w = profiles[p].w;
    *h = profiles[p].h;
    *fps = profiles[p].fps;
}

// ---- which backend ---------------------------------------------------------------------------

#ifdef __PROSPERO__
static int (*usb_probe)(void) = ds5_usb_present; // 1: a DualSense is on USB (tests set theirs)
#else
static int (*usb_probe)(void);
#endif

static pthread_mutex_t usb_once = PTHREAD_MUTEX_INITIALIZER;
static time_t usb_at;
static int usb_present;

// A look at USB opens devices: at most every 2 s, only before starting Remote Play.
static int usb_pad(void)
{
    if (!usb_probe)
        return 0;
    pthread_mutex_lock(&usb_once);
    if (time(NULL) - usb_at >= 2 || !usb_at) {
        usb_present = usb_probe();
        usb_at = time(NULL);
    }
    const int r = usb_present;
    pthread_mutex_unlock(&usb_once);
    return r;
}

void bc_set_usb_probe(int (*probe)(void))
{
    usb_probe = probe;
    usb_at = 0; // look again
}

int bc_rp_is_mine(int32_t user, int32_t foreground_raw)
{
    return user >= 0 && !console_is_dummy(user) && user == foreground_raw;
}

int bc_dummy_active(void)
{
    return dummy_session != 0;
}

const char *bc_notice(void)
{
    // Usually not needed (console tests 2026-12-11), but sometimes the controller stays with the
    // dummy's session until the user picks their account once.
    return dummy_session ? DUMMY_HINT : "";
}

// The H.265 switch Settings shows for the chosen method decides, also when Remote Play falls back
// to the encoder; the encoder makes H.265 only on firmware 13.00.
static int codec_h265(int b, int method)
{
    if (!prefs_get(method == 1 ? "golive_rp_hevc" : "golive_h265"))
        return 0;
    return b == REMOTE_PLAY || cap_hardware_h265(capture_firmware());
}

// Phase-1 backend choice: allow Remote Play only when a paired managed dummy user is selected;
// otherwise fall back to the hardware encoder. Snapshots the approved target uid in one read,
// and the codec from the same read of the method, so backend and codec always agree.
static int choose_backend(int log_fallback, int32_t *target_uid, int *target_dummy, int *h265)
{
    if (target_uid)
        *target_uid = -1;
    if (target_dummy)
        *target_dummy = 0;
    const int method = prefs_get("golive_method");
    int b = WIRELESS;
    const int32_t user = method == 1 ? rp_used() : -1;
    if (user >= 0 && console_is_dummy(user)) {
        if (target_uid)
            *target_uid = user;
        if (target_dummy)
            *target_dummy = 1;
        b = REMOTE_PLAY;
    } else if (method == 1 && log_fallback)
        LOG("broadcast: Remote Play requested, but no paired dummy user (%s) is selected; "
            "falling back to hardware encoder",
            CONSOLE_DUMMY_NAME);
    if (h265)
        *h265 = codec_h265(b, method);
    return b;
}

int bc_needs_pairing(void)
{
    return running_now ? backend == REMOTE_PLAY : choose_backend(0, NULL, NULL, NULL) == REMOTE_PLAY;
}

// What start/stop/worker share; each backend's run() below uses them.
static _Atomic int want, running, holding;
static _Atomic int video_h265; // snapshotted with the actual backend, never changed during run()

int bc_video_h265(void)
{
    int h265 = 0;
    if (running_now)
        return video_h265;
    choose_backend(0, NULL, NULL, &h265);
    return h265;
}
// bc_start's test-and-set of running, and the worker's way out: two presses on two request
// threads must not both start a session on the one struct of the Remote Play backend.
static pthread_mutex_t run_lock = PTHREAD_MUTEX_INITIALIZER;
static int exiting; // the worker is past run(): a start now would find nothing to keep it
static int user_changed; // guarded by run_lock; applies only to the current run
static unsigned starts; // bc_start calls: one during run()'s teardown runs it again

// ---- the wireless backend ----------------------------------------------------------------------

static int wireless_wanted(void)
{
    return want && voice_wanted();
}

static void wireless_video(const uint8_t *au, size_t n, int key)
{
    const bc_sink *s = sink;
    if (s && s->video)
        s->video(au, n, key);
}

static void wireless_audio(const uint8_t *opus, size_t n)
{
    const bc_sink *s = sink;
    if (s && s->audio)
        s->audio(opus, n);
}

static void wireless_live(void)
{
    set_state("live", "");
}

static const char *run_wireless(void)
{
    const capture_params p = {.width = profiles[profile].w,
                              .height = profiles[profile].h,
                              .fps = profiles[profile].fps,
                              .bitrate = bitrate_for(profile),
                              .h265 = video_h265,
                              .keep_going = wireless_wanted,
                              .video = wireless_video,
                              .audio = wireless_audio,
                              .live = wireless_live};
    LOG("broadcast: wireless capture, %dx%d at %d fps, %d bit/s", p.width, p.height, p.fps, p.bitrate);
    const char *why = capture_run(&p);
    if (!why && want && !voice_wanted())
        return NULL; // the call ended: Go Live with it
    return why;
}

#ifndef __PROSPERO__
static const char *run(int32_t target_uid, int is_dummy)
{
    (void)target_uid;
    (void)is_dummy;
    return "Broadcasting needs the console.";
}

static void rp_request_keyframe(void)
{
}

static void rp_stop(void)
{
}

static void rp_rescue(void)
{
}

static const char *rp_controller(void)
{
    return "ok";
}

#else

#include <dlfcn.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chiaki/regist.h>
#include <chiaki/session.h>

#include "ds5_usb.h"
#include "voice.h"
#include "voice_audio.h"

static ChiakiSession session;
static _Atomic int connected, quit, ds5_done, live;
static _Atomic ChiakiQuitReason quit_reason;
static unsigned frames, audio_frames, keyframes, lost_frames;

static void rp_log(ChiakiLogLevel level, const char *msg, void *user)
{
    (void)level;
    (void)user;
    LOG("remote play: %s", msg);
}

static void event_cb(ChiakiEvent *e, void *user)
{
    (void)user;
    if (e->type == CHIAKI_EVENT_CONNECTED)
        connected = 1;
    else if (e->type == CHIAKI_EVENT_QUIT) {
        LOG("broadcast: Remote Play ended (%s)", chiaki_quit_reason_string(e->quit.reason));
        quit_reason = e->quit.reason;
        quit = 1;
    } else if (e->type == CHIAKI_EVENT_LOGIN_PIN_REQUEST)
        quit = 1;
}

// One Annex-B access unit; H.265 key pictures use IDR/CRA types 19, 20, 21.
static int has_idr(const uint8_t *b, size_t n)
{
    for (size_t i = 0; i + 3 < n; i++) {
        if (b[i] != 0 || b[i + 1] != 0 || b[i + 2] != 1)
            continue;
        const int t = video_h265 ? (b[i + 3] >> 1) & 0x3f : b[i + 3] & 0x1f;
        if (video_h265 ? (i + 4 < n && (t == 19 || t == 20 || t == 21)) : (t == 5 || t == 7))
            return 1;
    }
    return 0;
}

static bool video_cb(uint8_t *buf, size_t size, int32_t frames_lost, bool recovered, void *user)
{
    (void)recovered;
    if (frames_lost > 0)
        lost_frames += (unsigned)frames_lost; // chiaki's count of frames Remote Play never delivered
    (void)user;
    int key = has_idr(buf, size);
    frames++;
    keyframes += key;
    const bc_sink *s = sink;
    if (s && s->video)
        s->video(buf, size, key);
    return true;
}

static void audio_header_cb(ChiakiAudioHeader *h, void *user)
{
    (void)user;
    LOG("broadcast: game audio %u ch %u Hz, %u samples per frame", h->channels, h->rate, h->frame_size);
}

static void audio_frame_cb(uint8_t *buf, size_t size, void *user)
{
    (void)user;
    audio_frames++;
    const bc_sink *s = sink;
    if (s && s->audio)
        s->audio(buf, size);
}

// live changes under it: a keyframe request (a stream thread) never reaches a session
// being torn down.
static pthread_mutex_t live_lock = PTHREAD_MUTEX_INITIALIZER;

static void rp_request_keyframe(void)
{
    pthread_mutex_lock(&live_lock);
    if (live)
        chiaki_session_request_idr(&session);
    pthread_mutex_unlock(&live_lock);
}

// DualSense USB report 0x01 to chiaki's controller state.
static void to_chiaki(const uint8_t *r, ChiakiControllerState *st)
{
    static const uint32_t dpad[8] = {
        CHIAKI_CONTROLLER_BUTTON_DPAD_UP,
        CHIAKI_CONTROLLER_BUTTON_DPAD_UP | CHIAKI_CONTROLLER_BUTTON_DPAD_RIGHT,
        CHIAKI_CONTROLLER_BUTTON_DPAD_RIGHT,
        CHIAKI_CONTROLLER_BUTTON_DPAD_RIGHT | CHIAKI_CONTROLLER_BUTTON_DPAD_DOWN,
        CHIAKI_CONTROLLER_BUTTON_DPAD_DOWN,
        CHIAKI_CONTROLLER_BUTTON_DPAD_DOWN | CHIAKI_CONTROLLER_BUTTON_DPAD_LEFT,
        CHIAKI_CONTROLLER_BUTTON_DPAD_LEFT,
        CHIAKI_CONTROLLER_BUTTON_DPAD_LEFT | CHIAKI_CONTROLLER_BUTTON_DPAD_UP,
    };
    static const struct {
        uint8_t byte, bit;
        uint32_t button;
    } map[] = {
        {8, 0x10, CHIAKI_CONTROLLER_BUTTON_BOX},   {8, 0x20, CHIAKI_CONTROLLER_BUTTON_CROSS},
        {8, 0x40, CHIAKI_CONTROLLER_BUTTON_MOON},  {8, 0x80, CHIAKI_CONTROLLER_BUTTON_PYRAMID},
        {9, 0x01, CHIAKI_CONTROLLER_BUTTON_L1},    {9, 0x02, CHIAKI_CONTROLLER_BUTTON_R1},
        {9, 0x10, CHIAKI_CONTROLLER_BUTTON_SHARE}, {9, 0x20, CHIAKI_CONTROLLER_BUTTON_OPTIONS},
        {9, 0x40, CHIAKI_CONTROLLER_BUTTON_L3},    {9, 0x80, CHIAKI_CONTROLLER_BUTTON_R3},
        {10, 0x01, CHIAKI_CONTROLLER_BUTTON_PS},   {10, 0x02, CHIAKI_CONTROLLER_BUTTON_TOUCHPAD},
    };
    chiaki_controller_state_set_idle(st);
    if ((r[8] & 0x0f) < 8)
        st->buttons |= dpad[r[8] & 0x0f];
    for (unsigned i = 0; i < sizeof map / sizeof *map; i++)
        if (r[map[i].byte] & map[i].bit)
            st->buttons |= map[i].button;
    st->left_x = (int16_t)((r[1] - 128) * 256);
    st->left_y = (int16_t)((r[2] - 128) * 256);
    st->right_x = (int16_t)((r[3] - 128) * 256);
    st->right_y = (int16_t)((r[4] - 128) * 256);
    st->l2_state = r[5];
    st->r2_state = r[6];
}

// ---- the USB controller (callbacks run on its thread and must not block) ---------

static void usb_log(void *user, const char *message)
{
    (void)user;
    LOG("broadcast: %s", message);
}

static void usb_controller(void *user, const ds5_usb_controller *decoded, const uint8_t report[64])
{
    (void)user;
    (void)decoded;
    ChiakiControllerState st;
    to_chiaki(report, &st);
    chiaki_session_set_controller_state(&session, &st);
}

static void usb_mic(void *user, const int16_t *mono, size_t n, int muted)
{
    (void)user;
    (void)muted; // already silence while the mute button is on
    vau_ext_mic(VAU_EXT_REMOTE_PLAY, mono, n);
}

static size_t usb_playback(void *user, int16_t *stereo, size_t n)
{
    size_t got = vau_ext_playback(VAU_EXT_REMOTE_PLAY, stereo, n);
    headset_volume_apply(user, stereo, got, 2, prefs_get("headset_volume"));
    return got;
}

static int usb_service(void *user)
{
    (void)user;
    return want && !quit ? 0 : 1;
}

static void *usb_main(void *arg)
{
    (void)arg;
    // parked: enable controller USB audio before restoring the Remote Play bridge.
    if (!cv_usb_audio_enabled()) { ds5_done = 1; return NULL; }
    ds5_usb_owner owner = DS5_USB_OWNER_INIT;
    int acquired = 1;
    for (int i = 0; i < 300 && want && !quit; ++i) { // 30 s: the worker deletes its pad and hands back first
        acquired = ds5_usb_owner_try(&owner, DS5_USB_OWNER_DIR, "remote_play", usb_log, NULL);
        if (acquired != 1)
            break;
        usleep(100000);
    }
    if (acquired || !want || quit) {
        if (!acquired)
            (void)ds5_usb_owner_release(&owner, 1); // No takeover occurred.
        LOG("broadcast: USB ownership unavailable or cancelled (%d)", acquired);
        ds5_done = 1;
        return NULL;
    }
    holding = 1;
    (void)vau_ext_acquire(VAU_EXT_REMOTE_PLAY);
    ds5_usb_config config;
    ds5_usb_default_config(&config);
    config.duration_ms = 0; // until the broadcast ends
    const ds5_usb_callbacks callbacks = {.log = usb_log, .controller = usb_controller, .microphone = usb_mic,
                                         .playback = usb_playback, .service = usb_service};
    ds5_usb_stats stats = {0};
    headset_volume volume = {0};
    int r = ds5_usb_run(&config, &callbacks, &volume, &stats);
    int verified = ds5_usb_handback_verified();
    if (!verified) {
        LOG("broadcast: handback not verified; recovering before releasing USB lock");
        verified = ds5_usb_recover() == DS5_USB_OK;
    }
    if (ds5_usb_owner_release(&owner, verified))
        LOG("broadcast: could not update USB taken marker");
    holding = 0; // The lock, including physical recovery, is now released.
    LOG("broadcast: controller released (%d): mic %llu frames, played %llu, %llu reports", r,
        (unsigned long long)stats.microphone_frames, (unsigned long long)stats.playback_frames,
        (unsigned long long)stats.controller_reports);
    ds5_done = 1;
    return NULL;
}

// ---- the session -------------------------------------------------------------------

static const char *run_once(int32_t target_uid, int is_dummy, int *retry)
{
    *retry = 0;
    ChiakiRegisteredHost host;
    uint64_t id = 0;
    int mine = 0; // Go Live as the user on screen: the USB controller plays through the session
    if (target_uid < 0 || rp_load_user(target_uid, &host, sizeof host, &id, &mine) != 0)
        return "Remote Play is not paired with this console.";
    if (is_dummy || console_is_dummy(target_uid))
        mine = 0; // dummy-approved transport never claims the player's controller, regardless of foreground

    if (!rp_chiaki_ready())
        return "Remote Play could not start.";

    static ChiakiLog log;
    chiaki_log_init(&log, CHIAKI_LOG_ERROR | CHIAKI_LOG_WARNING, rp_log, NULL);
    ChiakiConnectInfo info;
    memset(&info, 0, sizeof info);
    info.ps5 = true;
    info.host = "127.0.0.1";
    memcpy(info.regist_key, host.rp_regist_key, sizeof info.regist_key);
    memcpy(info.morning, host.rp_key, sizeof info.morning);
    // Remote Play presets stop at 1080p; HEVC is SDR.
    chiaki_connect_video_profile_preset(&info.video_profile,
                                        profiles[profile].h == 1080 ? CHIAKI_VIDEO_RESOLUTION_PRESET_1080p
                                                                    : CHIAKI_VIDEO_RESOLUTION_PRESET_720p,
                                        profiles[profile].fps == 60 ? CHIAKI_VIDEO_FPS_PRESET_60
                                                                    : CHIAKI_VIDEO_FPS_PRESET_30);
    info.video_profile.codec = video_h265 ? CHIAKI_CODEC_H265 : CHIAKI_CODEC_H264;
    // chiaki's presets (10/15 Mbit/s) outran a viewer's ~4 Mbit/s estimate and turned blocky
    // (console test 2026-12-10): use the same Auto or manual bitrate as wireless.
    info.video_profile.bitrate = (unsigned)(bitrate_for(profile) / 1000); // kbit/s
    info.packet_loss_max = 0.05;
    info.enable_idr_on_fec_failure = true;
    for (int i = 0; i < 8; i++)
        info.psn_account_id[i] = (uint8_t)(id >> (8 * i));

    connected = quit = ds5_done = dummy_session = 0;
    quit_reason = CHIAKI_QUIT_REASON_NONE;
    frames = audio_frames = keyframes = lost_frames = 0;
    if (chiaki_session_init(&session, &info, &log) != CHIAKI_ERR_SUCCESS)
        return "Remote Play could not start.";
    chiaki_session_set_event_cb(&session, event_cb, NULL);
    chiaki_session_set_video_sample_cb(&session, video_cb, NULL);
    ChiakiAudioSink audio = {NULL, audio_header_cb, audio_frame_cb};
    chiaki_session_set_audio_sink(&session, &audio);
    const char *why = NULL;
    const int reserve_controller = mine && want && vau_remote_play_reserve();
    if (mine && want && !reserve_controller)
        why = "Remote Play is still releasing the controller.";
    if (reserve_controller) {
        for (int i = 0; i < 300 && want && cv_holds_controller(); ++i)
            usleep(100000);
        if (cv_holds_controller())
            why = "Controller audio is still releasing. Try Go Live again.";
    }
    const int started = !why && want && chiaki_session_start(&session) == CHIAKI_ERR_SUCCESS;
    if (!started && !why && want)
        why = "Remote Play could not start.";
    for (int i = 0; !why && !connected && !quit && want && i < 200; i++) // 20 s
        usleep(100000);
    if (!why && !connected)
        why = quit ? "Remote Play refused the session." : want ? "Remote Play did not answer." : NULL;

    *retry = started && !connected && quit && want &&
             quit_reason == CHIAKI_QUIT_REASON_SESSION_REQUEST_RP_IN_USE;

    pthread_t usb;
    int usb_running = 0;
    if (!why && connected) {
        if (mine && want) { // not when Go Live was stopped (or the core quit) meanwhile
            LOG("broadcast: Remote Play connected, taking the controller");
            usb_running = pthread_create(&usb, NULL, usb_main, NULL) == 0;
            if (!usb_running)
                why = "The controller USB thread could not start.";
        } else if (is_dummy) {
            LOG("broadcast: Remote Play connected as dummy user (%s); the controller stays yours",
                CONSOLE_DUMMY_NAME);
            dummy_session = 1;
            app_alert("Go Live", DUMMY_HINT, NULL, 0);
        } else // another console user's session: the controller stays the user's own
            LOG("broadcast: Remote Play connected as another console user; the controller stays yours");
        pthread_mutex_lock(&live_lock);
        live = 1;
        pthread_mutex_unlock(&live_lock);
        set_state("live", "");
        unsigned tick = 0;
        while (!why && want && !quit && !(usb_running && ds5_done) && voice_wanted()) {
            usleep(200000);
            if (++tick % 25 == 0)
                LOG("broadcast: %u video frames (%u keyframes, %u lost), %u audio frames", frames, keyframes,
                    lost_frames, audio_frames);
        }
        pthread_mutex_lock(&live_lock);
        live = 0;
        pthread_mutex_unlock(&live_lock);
        dummy_session = 0;
        if (usb_running && ds5_done && want && !quit)
            why = "Plug the controller in by USB to broadcast.";
        else if (quit && want)
            why = "Remote Play ended.";
    }
    if (usb_running) {
        // The hand-back runs on the USB thread; a wedged ioctl must not keep the pad (and
        // Quit) waiting for ever: after 10 s re-enumerate it from here.
        ds5_usb_request_stop();
        for (int i = 0; i < 100 && !ds5_done; i++)
            usleep(100000);
        if (!ds5_done) {
            LOG("broadcast: the controller's USB thread is stuck, re-enumerating it");
            ds5_usb_rescue();
            for (int i = 0; i < 20 && !ds5_done; i++)
                usleep(100000);
        }
        if (!ds5_done) {
            vau_remote_play_release(0);
            LOG("broadcast: USB thread still stuck; keeping reservation, USB lock and session until it exits");
        }
        // Retain the session too: a delayed USB callback must not touch a freed session.
        // This broadcast worker is already detached; stop/API callers remain nonblocking.
        int joined = pthread_join(usb, NULL);
        if (joined) {
            LOG("broadcast: USB join failed (%d); keeping reservation and session", joined);
            return "The controller USB thread could not be joined. Restart the core.";
        }
    }
    if (usb_running)
        vau_ext_release(VAU_EXT_REMOTE_PLAY);
    if (started) { // its thread exists only then
        chiaki_session_stop(&session);
        chiaki_session_join(&session);
    }
    chiaki_session_fini(&session);
    if (reserve_controller)
        vau_remote_play_release(1);
    return why;
}

static const char *run(int32_t target_uid, int is_dummy)
{
    const char *why = NULL;
    for (int attempt = 0; attempt < 3 && want; ++attempt) {
        int retry;
        why = run_once(target_uid, is_dummy, &retry);
        if (!retry || attempt == 2 || !want) break;
        LOG("broadcast: Remote Play still in use; retrying in 2 seconds");
        for (int i = 0; i < 20 && want; ++i)
            usleep(100000);
    }
    return want ? why : NULL;
}

// ---- Remote Play: what the common parts below call -------------------------------------------

static void rp_stop(void)
{
}

static void rp_rescue(void)
{
    ds5_usb_rescue();
}

static const char *rp_controller(void)
{
    static const char *last = "ok";
    static time_t at;
    static pthread_mutex_t once = PTHREAD_MUTEX_INITIALIZER;
    // Both processes publish handback history. Never scan while either owns USB.
    if (strcmp(bc_state(), "off") != 0 && strcmp(bc_state(), "error") != 0)
        return last;
    if (!bc_rp_is_mine(rp_used(), rp_foreground()))
        return "ok";
    if (ds5_usb_owner_busy(DS5_USB_OWNER_DIR))
        return last;
    pthread_mutex_lock(&once);
    if (time(NULL) - at >= 2) { // the app asks every poll; a scan opens USB devices
        static const char *const names[] = {"ok", "replug", "unknown"};
        last = names[ds5_usb_replug_state()];
        at = time(NULL);
    }
    const char *r = last;
    pthread_mutex_unlock(&once);
    return r;
}
#endif

// ---- start, stop, the worker (both backends) ---------------------------------------------------

static void *worker(void *arg)
{
    (void)arg;
    const char *why;
    for (;;) {
        pthread_mutex_lock(&run_lock);
        const unsigned seen = starts;
        const int b = backend;
        const int32_t target_uid = rp_target_uid;
        const int target_dummy = rp_target_dummy;
        pthread_mutex_unlock(&run_lock);
        // A stop/start during teardown can select Remote Play for the next run. Check
        // USB there too (skipped for dummy transport), after the previous run has released it.
        if (b == REMOTE_PLAY && !target_dummy && !usb_pad())
            why = "Remote Play needs a DualSense connected by USB.";
        else
            why = b == WIRELESS ? run_wireless() : run(target_uid, target_dummy);
        pthread_mutex_lock(&run_lock);
        // A user switch can invalidate the borrowed capture process during cleanup.
        // Keep other failures visible; cleanup diagnostics remain in the helper log.
        if (user_changed && (!why || !strcmp(why, "Capture cleanup failed.")))
            why = "The console user changed.";
        // Stopped, then started again while run() was handing everything back: it saw the
        // stop, so it runs once more for the start (which was told yes).
        const int again = !why && want && starts != seen && voice_wanted();
        if (!again)
            exiting = 1;
        else {
            int32_t next_uid = -1;
            int next_dummy = 0;
            profile = prefs_get("golive_quality");
            int next_h265 = 0;
            backend = choose_backend(1, &next_uid, &next_dummy, &next_h265);
            video_h265 = next_h265;
            rp_target_uid = next_uid;
            rp_target_dummy = next_dummy;
        }
        pthread_mutex_unlock(&run_lock);
        if (!again)
            break;
        LOG("broadcast: started again while stopping");
        set_state("starting", "");
    }
    LOG("broadcast: off%s%s", why ? ": " : "", why ? why : "");
    set_state(why ? "error" : "off", why ? why : "");
    if (why) {
        stream_stop(); // the picture is gone: no frozen stream left in the call
        app_alert("Go Live stopped", why, NULL, 1); // the game is in front: say so there
    }
    pthread_mutex_lock(&run_lock);
    want = 0;
    running = 0;
    running_now = 0;
    rp_target_uid = -1;
    rp_target_dummy = 0;
    dummy_session = 0;
    exiting = 0;
    pthread_mutex_unlock(&run_lock);
    return NULL;
}

int bc_start(void)
{
    if (!voice_wanted()) {
        set_state("error", "Join a call first.");
        return -1;
    }
    pthread_mutex_lock(&run_lock);
    int32_t rp_user_id = rp_target_uid;
    int dummy = rp_target_dummy;
    int h265 = 0;
    const int b = running ? (int)backend : choose_backend(1, &rp_user_id, &dummy, &h265);
#ifdef __PROSPERO__
    if (!running && b == REMOTE_PLAY && !dummy && vau_remote_play_reserved()) {
        pthread_mutex_unlock(&run_lock);
        set_state("error", "Remote Play is still releasing the controller.");
        return -1;
    }
#endif
    if (b == REMOTE_PLAY && rp_user_id < 0) {
        pthread_mutex_unlock(&run_lock);
        set_state("error", "Remote Play is not paired with this console.");
        return -1;
    }
    // A repeat keeps its backend. Never probe USB for dummy transport or while Remote Play holds the pad.
    if (!running && b == REMOTE_PLAY && !dummy && !usb_pad()) {
        pthread_mutex_unlock(&run_lock);
        set_state("error", "Remote Play needs a DualSense connected by USB.");
        return -1;
    }
    // Once stopped, the old worker can still report a cleanup failure or timeout and
    // stop the Discord stream. Do not accept a replacement until that worker exits.
    if (running && (!want || exiting || user_changed)) {
        pthread_mutex_unlock(&run_lock);
        set_state("error", "Go Live is stopping, try again.");
        return -1;
    }
    want = 1;
    starts++;
    if (running) {
        pthread_mutex_unlock(&run_lock);
        return 0;
    }
    running = 1;
    user_changed = 0;
    backend = b;
    video_h265 = h265;
    running_now = 1;
    rp_target_uid = rp_user_id;
    rp_target_dummy = dummy;
    profile = prefs_get("golive_quality");
    set_state("starting", "");
    pthread_t t;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    int failed = pthread_create(&t, &attr, worker, NULL) != 0;
    pthread_attr_destroy(&attr);
    if (failed) {
        want = running = running_now = 0;
        rp_target_uid = -1;
        rp_target_dummy = 0;
    }
    pthread_mutex_unlock(&run_lock);
    if (failed) {
        set_state("error", "Broadcasting could not start.");
        return -1;
    }
    return 0;
}

void bc_stop(void)
{
    want = 0;
    rp_stop();
}

void bc_stop_user_changed(void)
{
    pthread_mutex_lock(&run_lock);
    if (running && !exiting)
        user_changed = 1;
    want = 0;
    pthread_mutex_unlock(&run_lock);
    // The PS5 can tear capture down before the 2 s user poll sees the switch: name the cause.
    pthread_mutex_lock(&lock);
    if (strcmp(state, "error") == 0 && strcmp(error, "Capture cleanup failed.") == 0)
        snprintf(error, sizeof error, "The console user changed.");
    pthread_mutex_unlock(&lock);
    rp_stop();
}

int bc_holds_controller(void)
{
    return holding; // only the Remote Play backend ever sets it
}

void bc_rescue_controller(void)
{
    rp_rescue();
}

int bc_paced(void)
{
    return backend == WIRELESS; // never Remote Play's own video thread: it must not wait
}

void bc_request_keyframe(void)
{
    if (backend == WIRELESS)
        capture_request_keyframe();
    else
        rp_request_keyframe();
}

const char *bc_controller(void)
{
    // Only same-user Remote Play needs this prompt; dummy transport never claims the controller.
    if (running_now) {
        if (backend == WIRELESS || rp_target_dummy)
            return "ok";
    } else {
        int dummy = 0;
        if (choose_backend(0, NULL, &dummy, NULL) == WIRELESS || dummy)
            return "ok";
    }
    return rp_controller();
}
