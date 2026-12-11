// SPDX-License-Identifier: AGPL-3.0-or-later
// The control API's request helpers (src/web.c, included for its statics): ids, query
// strings, %-decoding, the image proxy's allowlist, the REST reply wrapper and the core key.
#define http_request web_http_request
#define vau_routes web_routes
#define usb_headset_devices web_usb_devices
#define ga_tv_app_ready web_ga_tv_app_ready
#define hs_power web_hs_power
#define remote_auth_restart web_remote_auth_restart
#define rp_users web_rp_users
#define rp_used web_rp_used
#define rp_foreground web_rp_foreground
#define rp_pair web_rp_pair
#define rp_unpair web_rp_unpair
#define rp_use web_rp_use
#define rp_pair_state web_rp_pair_state
#define rp_pair_error web_rp_pair_error
#define bc_needs_pairing web_bc_needs_pairing
#define bc_dummy_active web_bc_dummy_active
#define bc_notice web_bc_notice
#include "../src/web.c"
#undef http_request
#undef vau_routes
#undef usb_headset_devices
#undef ga_tv_app_ready
#undef hs_power
#undef remote_auth_restart
#undef rp_users
#undef rp_used
#undef rp_foreground
#undef rp_pair
#undef rp_unpair
#undef rp_use
#undef rp_pair_state
#undef rp_pair_error
#undef bc_needs_pairing
#undef bc_dummy_active
#undef bc_notice

#include <assert.h>
#include <signal.h>
#include <sys/stat.h>

// Real rp_pair.c symbols (renamed above only for web.c's calls) for storage tests.
int rp_use(int32_t user);
int32_t rp_used(void);
int rp_unpair(int32_t user);

#ifdef WEB_TEST_LOCAL_CONSOLE_USER
// Deterministic test-local console_user fake used only before src/console_user.c is linked.
static struct {
    int32_t uid;
    char name[64];
} fake_console_users[RP_MAX_USERS];
static int fake_console_user_count;
static int32_t fake_console_fg = -1, fake_console_last_real = -1;
static uint32_t fake_console_gen = 1;

static void console_user_test_reset(void)
{
    fake_console_user_count = 0;
    fake_console_fg = fake_console_last_real = -1;
    fake_console_gen = 1;
}

static void console_user_test_name(int32_t uid, const char *name, int lookup_ok)
{
    (void)lookup_ok;
    for (int i = 0; i < fake_console_user_count; i++) {
        if (fake_console_users[i].uid == uid) {
            snprintf(fake_console_users[i].name, sizeof fake_console_users[i].name, "%s", name ? name : "");
            return;
        }
    }
    if (fake_console_user_count < RP_MAX_USERS) {
        fake_console_users[fake_console_user_count].uid = uid;
        snprintf(fake_console_users[fake_console_user_count].name,
                 sizeof fake_console_users[fake_console_user_count].name, "%s", name ? name : "");
        fake_console_user_count++;
    }
}

static void console_user_test_foreground(int32_t uid)
{
    int32_t prev = console_effective_user();
    fake_console_fg = uid;
    if (uid >= 0 && !console_is_dummy(uid))
        fake_console_last_real = uid;
    if (console_effective_user() != prev)
        fake_console_gen++;
}

int32_t console_foreground_raw(void) { return fake_console_fg; }
void console_user_poll(void) {}

int32_t console_dummy_user(void)
{
    for (int i = 0; i < fake_console_user_count; i++)
        if (strcmp(fake_console_users[i].name, CONSOLE_DUMMY_NAME) == 0)
            return fake_console_users[i].uid;
    return -1;
}

int console_is_dummy(int32_t uid)
{
    int32_t d = console_dummy_user();
    return uid >= 0 && d >= 0 && uid == d;
}

int32_t console_effective_user(void)
{
    if (fake_console_fg < 0)
        return -1;
    return console_is_dummy(fake_console_fg) ? fake_console_last_real : fake_console_fg;
}

uint32_t console_identity_generation(void) { return fake_console_gen; }
#else
#include "console_user_test.h"
#endif

static rp_user web_rp_list[RP_MAX_USERS];
static int web_rp_count;
static int32_t web_rp_use_val = -1, web_rp_fg_val = -1;
static int web_bc_needs_pairing_val, web_bc_dummy_active_val;
static const char *web_bc_notice_val = "";
static const char *web_rp_pair_state_val = "idle", *web_rp_pair_error_val = "";
static int web_pair_calls, web_unpair_calls, web_use_calls;
static int32_t web_last_pair_user = -1, web_last_unpair_user = -1, web_last_use_user = -1;
static char web_last_pair_pin[32];

int web_rp_users(rp_user *out, int max)
{
    int n = web_rp_count < max ? web_rp_count : max;
    for (int i = 0; i < n; i++)
        out[i] = web_rp_list[i];
    return n;
}
int32_t web_rp_used(void) { return web_rp_use_val; }
int32_t web_rp_foreground(void) { return web_rp_fg_val; }
int web_rp_pair(int32_t user, const char *pin)
{
    web_pair_calls++;
    web_last_pair_user = user;
    snprintf(web_last_pair_pin, sizeof web_last_pair_pin, "%s", pin ? pin : "");
    return 0;
}
int web_rp_unpair(int32_t user)
{
    web_unpair_calls++;
    web_last_unpair_user = user;
    return 0;
}
int web_rp_use(int32_t user)
{
    web_use_calls++;
    web_last_use_user = user;
    return 0;
}
const char *web_rp_pair_state(void) { return web_rp_pair_state_val; }
const char *web_rp_pair_error(void) { return web_rp_pair_error_val; }
int web_bc_needs_pairing(void) { return web_bc_needs_pairing_val; }
int web_bc_dummy_active(void) { return web_bc_dummy_active_val; }
const char *web_bc_notice(void) { return web_bc_notice_val; }

static int power_calls, power_on;
int web_hs_power(int on)
{
    power_calls++;
    power_on = on;
    return 0;
}

static void bluetooth_power(void)
{
    const char *invalid[] = {"", "{}", "null", "{\"on\":null}", "{\"on\":0}", "{\"on\":\"true\"}", "{\"on\":[]}"};
    for (size_t i = 0; i < sizeof invalid / sizeof *invalid; i++) {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        api_bt(sv[0], "/api/bt/power", invalid[i]);
        close(sv[0]); close(sv[1]);
        assert(power_calls == 0);
    }
    for (int on = 0; on < 2; on++) {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        api_bt(sv[0], "/api/bt/power", on ? "{\"on\":true}" : "{\"on\":false}");
        close(sv[0]); close(sv[1]);
        assert(power_calls == on + 1 && power_on == on);
    }
}
static int qr_restarts;
void web_remote_auth_restart(void) { ++qr_restarts; }

static atomic_int audio_ready_calls;
void web_ga_tv_app_ready(void)
{
    atomic_fetch_add(&audio_ready_calls, 1);
}

http_response http_request(const char *, const char *, const char *, const char *);
static int declining, decline_requests;
static pthread_mutex_t drain_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t drain_cv = PTHREAD_COND_INITIALIZER;
static int drain_arm, drain_entered, drain_release;
http_response web_http_request(const char *method, const char *path, const char *json, const char *token)
{
    pthread_mutex_lock(&drain_mu);
    if (drain_arm) {
        drain_entered = 1;
        pthread_cond_broadcast(&drain_cv);
        while (!drain_release)
            pthread_cond_wait(&drain_cv, &drain_mu);
        pthread_mutex_unlock(&drain_mu);
        return (http_response){.status = 204};
    }
    pthread_mutex_unlock(&drain_mu);
    if (!declining) return http_request(method, path, json, token);
    assert(!strcmp(method, "POST"));
    assert(!strcmp(path, "/channels/1165665327712063540/call/stop-ringing"));
    assert(!strcmp(json, "{\"recipients\":[\"123\"]}"));
    decline_requests++;
    return (http_response){.status = 204};
}

static struct { void *p; size_t size; } decline_allocations[32];
static size_t decline_allocated;
static void *decline_malloc(size_t size)
{
    assert(decline_allocated < 32);
    void *p = malloc(size);
    assert(p);
    decline_allocations[decline_allocated].p = p;
    decline_allocations[decline_allocated++].size = size;
    return p;
}
static void decline_free(void *p)
{
    for (size_t i = 0; i < decline_allocated; i++)
        if (decline_allocations[i].p == p) {
            memset(p, 'x', decline_allocations[i].size - 1);
            ((char *)p)[decline_allocations[i].size - 1] = 0;
            return; // Retain poisoned allocations until the handler returns.
        }
    assert(!p);
}
static void decline_call(void)
{
    cJSON *ready = cJSON_Parse("{\"user\":{\"id\":\"123\",\"username\":\"Tester\"}}");
    chat_dispatch("READY", ready);
    cJSON_Delete(ready);
    cJSON_Hooks hooks = {decline_malloc, decline_free};
    cJSON_InitHooks(&hooks);
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    declining = 1;
    api_voice_decline(sv[0], "{\"channel\":\"1165665327712063540\"}");
    declining = 0;
    assert(decline_requests == 1);
    cJSON_InitHooks(NULL);
    for (size_t i = 0; i < decline_allocated; i++) free(decline_allocations[i].p);
    close(sv[0]);
    close(sv[1]);
}

static const char *audio_owner = "app";
static int audio_choice, audio_fallback;
static vau_route_status audio_input = {0, "app", 0};
void web_routes(vau_route_status *speaker, vau_route_status *microphone)
{
    *speaker = (vau_route_status){audio_choice, audio_owner, audio_fallback};
    *microphone = audio_input;
}

static usb_headset_device usb_fixture[] = {
    {.vid = 0x1234, .pid = 0x5678, .name = "Desk mic", .can_record = 1, .eligible = 1, .active = 1, .active_in = 1,
     .reason = "In use"},
    {.vid = 0xffff, .pid = 1, .name = "PS5 headset", .can_play = 1, .can_record = 1,
     .kernel_driver_attached = 1, .reason = "PS5 is using it; taken during calls"},
    {.vid = 2, .pid = 3, .name = "USB DAC", .can_play = 1, .reason = "Replug to use again"},
};
static size_t usb_count;
size_t web_usb_devices(usb_headset_device *out, size_t capacity)
{
    for (size_t i = 0; out && i < capacity && i < usb_count; i++) out[i] = usb_fixture[i];
    return usb_count;
}

static void usb_inventory_json(void)
{
    for (usb_count = 0; usb_count <= 3; usb_count += 3) {
        char *json = voice_json();
        cJSON *o = cJSON_Parse(json);
        free(json);
        assert(o);
        cJSON *devices = cJSON_GetObjectItemCaseSensitive(o, "usb_devices");
        assert(cJSON_IsArray(devices) && cJSON_GetArraySize(devices) == (int)usb_count);
        for (size_t i = 0; i < usb_count; i++) {
            cJSON *d = cJSON_GetArrayItem(devices, (int)i);
            assert(cJSON_GetNumberValue(cJSON_GetObjectItem(d, "vid")) == usb_fixture[i].vid);
            assert(cJSON_GetNumberValue(cJSON_GetObjectItem(d, "pid")) == usb_fixture[i].pid);
            assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(d, "name")), usb_fixture[i].name));
            assert(cJSON_IsTrue(cJSON_GetObjectItem(d, "play")) == usb_fixture[i].can_play);
            assert(cJSON_IsTrue(cJSON_GetObjectItem(d, "record")) == usb_fixture[i].can_record);
            assert(cJSON_IsTrue(cJSON_GetObjectItem(d, "ps5")) == usb_fixture[i].kernel_driver_attached);
            assert(cJSON_IsTrue(cJSON_GetObjectItem(d, "active")) == usb_fixture[i].active);
            assert(cJSON_IsTrue(cJSON_GetObjectItem(d, "active_out")) == usb_fixture[i].active_out);
            assert(cJSON_IsTrue(cJSON_GetObjectItem(d, "active_in")) == usb_fixture[i].active_in);
            assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(d, "reason")), usb_fixture[i].reason));
        }
        cJSON_Delete(o);
    }
    usb_count = 0;
}

static void usb_prefs_api(void)
{
    char directory[] = "/tmp/web-usb-prefs-XXXXXX";
    assert(mkdtemp(directory));
    prefs_load(directory, 1);
    const char *bodies[] = {
        "{\"usb_headset\":2,\"usb_headset_vid\":4660,\"usb_headset_pid\":22136}",
        "{\"usb_headset\":3}", "{\"usb_headset\":1}", "{\"usb_headset\":0}",
        "{\"usb_headset\":4}", "{\"usb_headset_vid\":65536}", "{\"usb_headset_pid\":-1}",
        "{\"usb_headset\":1.5}", "{\"usb_headset_vid\":\"4660\"}"
    };
    for (size_t i = 0; i < sizeof bodies / sizeof *bodies; i++) {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        api_prefs(sv[0], bodies[i]);
        close(sv[0]);
        char reply[2048];
        ssize_t n = read(sv[1], reply, sizeof reply - 1);
        assert(n > 0);
        reply[n] = 0;
        close(sv[1]);
        assert(strstr(reply, i < 4 ? "202 Accepted" : "400 Bad Request"));
    }
    prefs_load(directory, 1);
    assert(prefs_get("usb_headset") == 0 && prefs_get("usb_headset_vid") == 4660 && prefs_get("usb_headset_pid") == 22136);
    // R1-16: api_prefs must validate every field before applying or persisting any.
    {
        int before = prefs_get("call_volume");
        int before_mic = prefs_get("mic_gain");
        const char *bad_multi[] = {
            "{\"call_volume\":8,\"mic_gain\":999}",
            "{\"call_volume\":8,\"unknown_setting\":1}",
            "{\"call_volume\":8,\"mic_gain\":1.5}",
            "{\"call_volume\":8,\"mic_gain\":\"7\"}",
            "{\"call_volume\":8,\"mic_gain\":2147483648}"
        };
        for (size_t i = 0; i < sizeof bad_multi / sizeof *bad_multi; i++) {
            int sv[2];
            assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
            api_prefs(sv[0], bad_multi[i]);
            close(sv[0]);
            char reply[2048];
            ssize_t n = read(sv[1], reply, sizeof reply - 1);
            assert(n > 0);
            reply[n] = 0;
            close(sv[1]);
            assert(strstr(reply, "400 Bad Request"));
            assert(prefs_get("call_volume") == before && prefs_get("mic_gain") == before_mic);
        }
        prefs_load(directory, 1);
        assert(prefs_get("call_volume") == before && prefs_get("mic_gain") == before_mic);
        // A valid multi-field update applies and persists every field atomically.
        {
            int sv[2];
            assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
            api_prefs(sv[0], "{\"call_volume\":8,\"mic_gain\":7}");
            close(sv[0]);
            char reply[2048];
            ssize_t n = read(sv[1], reply, sizeof reply - 1);
            assert(n > 0);
            reply[n] = 0;
            close(sv[1]);
            assert(strstr(reply, "202 Accepted"));
            assert(prefs_get("call_volume") == 8 && prefs_get("mic_gain") == 7);
            prefs_load(directory, 1);
            assert(prefs_get("call_volume") == 8 && prefs_get("mic_gain") == 7);
        }
        // R11-14: unloaded prefs returns 503 without mutating values.
        prefs_load(directory, -1);
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        api_prefs(sv[0], "{\"call_volume\":9}");
        close(sv[0]);
        char reply[2048];
        ssize_t n = read(sv[1], reply, sizeof reply - 1);
        assert(n > 0);
        reply[n] = 0;
        close(sv[1]);
        assert(strstr(reply, "503 Service Unavailable"));
        assert(prefs_get("call_volume") == before);
        prefs_load(directory, 1);
        assert(prefs_get("call_volume") == 8 && prefs_get("mic_gain") == 7);
    }
    // Inventory survives Off, including the kernel-held device and its explanation.
    usb_inventory_json();
    char path[256];
    snprintf(path, sizeof path, "%s/prefs-00000001", directory);
    assert(unlink(path) == 0 && rmdir(directory) == 0);
}

static void relay_api(const char *key)
{
    cJSON *ready = cJSON_Parse("{\"user\":{\"id\":\"123\",\"username\":\"Tester\"}}");
    chat_dispatch("READY", ready);
    cJSON_Delete(ready);
    char me[32]; assert(chat_me_id(me, sizeof me));
    char directory[] = "/tmp/web-relay-prefs-XXXXXX";
    assert(mkdtemp(directory));
    prefs_load(directory, 1);
    char *text = voice_json();
    cJSON *json = cJSON_Parse(text); free(text);
    cJSON *overlay = cJSON_GetObjectItemCaseSensitive(json, "overlay");
    assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(overlay, "relay")));
    assert(!cJSON_GetObjectItemCaseSensitive(overlay, "pick"));
    cJSON_Delete(json);
    const char *bodies[] = {"{}", "{\"dir\":\"both\"}", "{\"dir\":\"input\"}", "{\"dir\":\"output\"}"};
    for (int i = 0; i < 6; i++) {
        int sv[2]; assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        const char *body = bodies[i < 2 ? 2 : i - 2];
        char request[1024];
        int length = snprintf(request, sizeof request,
            "POST /api/voice/relay_pick HTTP/1.0\r\nHost: localhost\r\n%sX-Core-Key: %s\r\nContent-Length: %zu\r\n\r\n%s",
            i == 0 ? "" : "X-Discord-Native: 1\r\n", i == 1 ? "wrong" : key, strlen(body), body);
        assert(write(sv[1], request, (size_t)length) == length);
        handle(sv[0], 1); close(sv[0]);
        char response[2048]; ssize_t n = read(sv[1], response, sizeof response - 1); close(sv[1]);
        assert(n > 0); response[n] = 0;
        assert(strstr(response, i < 2 ? "403 Forbidden" : i < 4 ? "400 Bad Request" : "202 Accepted"));
    }
    chat_reset();
    text = voice_json(); json = cJSON_Parse(text); free(text);
    overlay = cJSON_GetObjectItemCaseSensitive(json, "overlay");
    cJSON *pick = cJSON_GetObjectItemCaseSensitive(overlay, "pick");
    assert(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(pick, "seq")) == 2);
    assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(pick, "dir")), "output"));
    assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(pick, "result")), "failed")); // Host reload refuses.
    assert(prefs_get("overlay") == 1 && prefs_get("speaker") == 0 && prefs_get("microphone") == 0);
    cJSON_Delete(json);
    char path[256]; snprintf(path, sizeof path, "%s/prefs-00000001", directory);
    // A failed pick only previews overlay in RAM; the file may never have been written.
    assert((unlink(path) == 0 || errno == ENOENT) && rmdir(directory) == 0);
}

static void effective_owner_json(void)
{
    static const char *const owners[] = {"app", "bluetooth", "usb_headset"};
    for (unsigned i = 0; i < sizeof owners / sizeof owners[0]; ++i) {
        audio_owner = owners[i];
        char *json = voice_json();
        assert(json);
        cJSON *o = cJSON_Parse(json);
        free(json);
        assert(o);
        assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(o, "controller_available")));
        assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(o, "controller")), "off"));
        cJSON *owner = cJSON_GetObjectItemCaseSensitive(o, "effective_owner");
        assert(cJSON_IsString(owner) && !strcmp(owner->valuestring, owners[i]));
        cJSON *output = cJSON_GetObjectItemCaseSensitive(o, "output");
        const char *legacy = i == 0 ? "tv" : owners[i];
        assert(cJSON_IsString(output) && !strcmp(output->valuestring, legacy));
        cJSON *speaker = cJSON_GetObjectItemCaseSensitive(o, "speaker");
        cJSON *microphone = cJSON_GetObjectItemCaseSensitive(o, "microphone");
        assert(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(speaker, "choice")) == 0);
        assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(speaker, "effective")), owners[i]));
        assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(speaker, "fallback")));
        assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(microphone, "effective")), "app"));
        cJSON *preferences = cJSON_GetObjectItemCaseSensitive(o, "prefs");
        cJSON *saved = cJSON_GetObjectItemCaseSensitive(preferences, "controller_audio");
        assert(cJSON_IsNumber(saved) && saved->valueint == prefs_get("controller_audio"));
        cJSON_Delete(o);
    }
    audio_owner = "bluetooth";
    audio_choice = 4;
    audio_fallback = 1;
    audio_input = (vau_route_status){3, "bluetooth", 0};
    char *json = voice_json();
    cJSON *o = cJSON_Parse(json);
    free(json);
    assert(o);
    cJSON *speaker = cJSON_GetObjectItemCaseSensitive(o, "speaker");
    cJSON *microphone = cJSON_GetObjectItemCaseSensitive(o, "microphone");
    assert(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(speaker, "choice")) == 4);
    assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(speaker, "effective")), "bluetooth"));
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(speaker, "fallback")));
    assert(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(microphone, "choice")) == 3);
    assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(microphone, "effective")), "bluetooth"));
    assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(microphone, "fallback")));
    cJSON_Delete(o);
    audio_owner = "app";
    audio_choice = audio_fallback = 0;
    audio_input = (vau_route_status){0, "app", 0};
}

static void remoteplay_dummy_api(void)
{
    // 1. No dummy user: /api/voice reports exists/activated/paired/in_use all false.
    console_user_test_reset();
    console_user_test_name(0x100, "Player", 1);
    console_user_test_foreground(0x100);
    console_user_poll();
    memset(web_rp_list, 0, sizeof web_rp_list);
    web_rp_list[0] = (rp_user){.id = 0x100, .name = "Player", .has_account = 1, .paired = 0};
    web_rp_count = 1;
    web_rp_fg_val = 0x100;
    web_rp_use_val = -1;
    web_bc_needs_pairing_val = 0;
    web_bc_dummy_active_val = 0;
    web_bc_notice_val = "";
    char *json = voice_json();
    cJSON *o = cJSON_Parse(json);
    free(json);
    assert(o);
    cJSON *bc = cJSON_GetObjectItemCaseSensitive(o, "broadcast");
    cJSON *dummy = cJSON_GetObjectItemCaseSensitive(bc, "dummy");
    assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(dummy, "exists")));
    assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(dummy, "activated")));
    assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(dummy, "paired")));
    assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(dummy, "in_use")));
    assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(dummy, "active")));
    assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(dummy, "id")), ""));
    assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(bc, "notice")), ""));
    assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(bc, "backend")), "wireless"));
    cJSON *users = cJSON_GetObjectItemCaseSensitive(bc, "users");
    assert(cJSON_GetArraySize(users) == 1);
    assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(users, 0), "dummy")));
    cJSON_Delete(o);

    // 2. Dummy exists, not activated and not paired.
    console_user_test_reset();
    console_user_test_name(0x100, "Player", 1);
    console_user_test_name(0x200, CONSOLE_DUMMY_NAME, 1);
    console_user_test_foreground(0x100);
    console_user_poll();
    web_rp_list[1] = (rp_user){.id = 0x200, .name = CONSOLE_DUMMY_NAME, .has_account = 0, .paired = 0};
    web_rp_count = 2;
    json = voice_json();
    o = cJSON_Parse(json);
    free(json);
    assert(o);
    bc = cJSON_GetObjectItemCaseSensitive(o, "broadcast");
    dummy = cJSON_GetObjectItemCaseSensitive(bc, "dummy");
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(dummy, "exists")));
    assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(dummy, "activated")));
    assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(dummy, "paired")));
    assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(dummy, "in_use")));
    assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(dummy, "id")), "00000200"));
    users = cJSON_GetObjectItemCaseSensitive(bc, "users");
    assert(cJSON_GetArraySize(users) == 2);
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(users, 1), "dummy")));
    cJSON_Delete(o);

    // 3. Dummy activated, paired, selected and live: notice and all existing fields preserved.
    web_rp_list[1] = (rp_user){.id = 0x200, .name = CONSOLE_DUMMY_NAME, .has_account = 1, .paired = 1,
                               .console = "PS5-LivingRoom", .since = 1700000000};
    web_rp_use_val = 0x200;
    web_bc_needs_pairing_val = 1;
    web_bc_dummy_active_val = 1;
    web_bc_notice_val = "Press the PS button on your controller and pick your account.";
    json = voice_json();
    o = cJSON_Parse(json);
    free(json);
    assert(o);
    bc = cJSON_GetObjectItemCaseSensitive(o, "broadcast");
    dummy = cJSON_GetObjectItemCaseSensitive(bc, "dummy");
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(dummy, "exists")));
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(dummy, "activated")));
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(dummy, "paired")));
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(dummy, "in_use")));
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(dummy, "active")));
    assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(bc, "use")), "00000200"));
    assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(bc, "backend")), "remote_play"));
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(bc, "paired")));
    assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(bc, "pair_user")), CONSOLE_DUMMY_NAME));
    assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(bc, "pair_console")), "PS5-LivingRoom"));
    assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(bc, "notice")),
                   "Press the PS button on your controller and pick your account."));
    cJSON_Delete(o);

    // 4. Remote Play endpoints forward explicit dummy uid without remapping to real owner.
    web_pair_calls = web_unpair_calls = web_use_calls = 0;
    const struct {
        const char *path;
        const char *body;
    } reqs[] = {
        {"/api/remoteplay/pair", "{\"user\":\"00000200\",\"pin\":\"12345678\"}"},
        {"/api/remoteplay/use", "{\"user\":\"00000200\"}"},
        {"/api/remoteplay/unpair", "{\"user\":\"00000200\"}"},
    };
    for (size_t i = 0; i < sizeof reqs / sizeof *reqs; i++) {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        api_remoteplay(sv[0], reqs[i].path, reqs[i].body);
        close(sv[0]);
        char reply[1024];
        ssize_t n = read(sv[1], reply, sizeof reply - 1);
        close(sv[1]);
        assert(n > 0);
        reply[n] = 0;
        assert(strstr(reply, "202 Accepted"));
    }
    assert(web_pair_calls == 1 && web_last_pair_user == 0x200 && !strcmp(web_last_pair_pin, "12345678"));
    assert(web_use_calls == 1 && web_last_use_user == 0x200);
    assert(web_unpair_calls == 1 && web_last_unpair_user == 0x200);

    // 5. Real rp_pair.c storage: dummy pairing stays under dummy uid, never remapped to real owner.
    char rpdir[] = "/tmp/web-rp-dummy-XXXXXX";
    assert(mkdtemp(rpdir));
    rp_init(rpdir);
    const char dummy_keys[16] = "DUMMY_PAIR_KEYS";
    const char owner_keys[16] = "OWNER_PAIR_KEYS";
    assert(rp_save_pairing(0x200, dummy_keys, sizeof dummy_keys, "PS5-Test", CONSOLE_DUMMY_NAME) == 0);
    char bin_dummy[256], txt_dummy[256], bin_owner[256], use_file[256];
    snprintf(bin_dummy, sizeof bin_dummy, "%s/remoteplay-00000200.bin", rpdir);
    snprintf(txt_dummy, sizeof txt_dummy, "%s/remoteplay-00000200.txt", rpdir);
    snprintf(bin_owner, sizeof bin_owner, "%s/remoteplay-00000100.bin", rpdir);
    snprintf(use_file, sizeof use_file, "%s/remoteplay-use", rpdir);
    struct stat st;
    assert(stat(bin_dummy, &st) == 0 && (st.st_mode & 0777) == 0600 && st.st_size == (off_t)sizeof dummy_keys);
    assert(stat(txt_dummy, &st) == 0);
    assert(stat(bin_owner, &st) != 0); // never remapped to the real owner
    assert(rp_is_paired(0x200) && !rp_is_paired(0x100) && rp_used() == 0x200);
    // Verify remoteplay-use holds the dummy uid and txt records the dummy name.
    FILE *uf = fopen(use_file, "r");
    char buf[128] = "";
    assert(uf && fgets(buf, sizeof buf, uf) && !strcmp(buf, "00000200\n"));
    fclose(uf);
    FILE *tf = fopen(txt_dummy, "r");
    assert(tf && fgets(buf, sizeof buf, tf) && !strcmp(buf, "PS5-Test\n"));
    assert(fgets(buf, sizeof buf, tf) && !strcmp(buf, CONSOLE_DUMMY_NAME "\n"));
    fclose(tf);
    // Pairing a normal user keeps its files separate and does not overwrite dummy remoteplay-use.
    assert(rp_save_pairing(0x100, owner_keys, sizeof owner_keys, "PS5-Test", "Player") == 0);
    assert(stat(bin_owner, &st) == 0 && rp_is_paired(0x100) && rp_used() == 0x200);
    assert(rp_use(0x100) == 0 && rp_used() == 0x100);
    assert(rp_use(0x200) == 0 && rp_used() == 0x200);
    // Selection failure is reported, but pairing keys remain available for retry.
    assert(remove(use_file) == 0 && mkdir(use_file, 0700) == 0);
    assert(rp_save_pairing(0x200, dummy_keys, sizeof dummy_keys, "PS5-Test", CONSOLE_DUMMY_NAME) == -1);
    assert(rp_is_paired(0x200));
    assert(rmdir(use_file) == 0 && rp_use(0x200) == 0);
    // Zero-account error text distinguishes dummy (offline activation + reboot) from normal user.
    assert(console_dummy_user() == 0x200);
    assert(console_is_dummy(0x200) && !console_is_dummy(0x100));
    assert(strstr(rp_zero_account_error(0x100), "PSN account id"));
    assert(strstr(rp_zero_account_error(0x200), "offline activation") &&
           strstr(rp_zero_account_error(0x200), "reboot"));
    assert(rp_unpair(0x200) == 0 && !rp_is_paired(0x200) && stat(bin_dummy, &st) != 0 && stat(use_file, &st) != 0);
    assert(rp_unpair(0x100) == 0 && !rp_is_paired(0x100));
    rp_init("");
    assert(rmdir(rpdir) == 0);

    // Reset identity and web fakes so later tests see clean defaults.
    console_user_test_reset();
    web_rp_count = 0;
    web_rp_use_val = web_rp_fg_val = -1;
    web_bc_needs_pairing_val = web_bc_dummy_active_val = 0;
    web_bc_notice_val = "";
}

// main.c's, which this test does not link.
static pthread_mutex_t signout_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t signout_cv = PTHREAD_COND_INITIALIZER;
static int signout_arm, signout_entered, signout_release, signout_rc = -1;
int core_sign_out(void)
{
    pthread_mutex_lock(&signout_mu);
    int rc = signout_rc;
    if (signout_arm) {
        signout_entered = 1;
        pthread_cond_broadcast(&signout_cv);
        while (!signout_release)
            pthread_cond_wait(&signout_cv, &signout_mu);
        rc = signout_rc;
    }
    pthread_mutex_unlock(&signout_mu);
    return rc;
}
static atomic_int quit_calls;
static atomic_int last_forget_token = -1;
void core_quit(int forget_token)
{
    assert(atomic_load(&quitting) == QUIT_ACTIVE); // published before teardown begins
    atomic_store(&last_forget_token, forget_token);
    atomic_fetch_add(&quit_calls, 1);
}
void core_end_calls(void)
{
}
void app_alert(const char *context, const char *text, const char *icon, int urgent)
{
    (void)context, (void)text, (void)icon, (void)urgent;
}

static int allowed(const char *url)
{
    char host[128];
    return image_target(url, host) != NULL;
}

// What reply_rest sends for a Discord reply, read back from a socket pair.
static void rest_reply(int status, const char *body, char *out, size_t cap)
{
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    http_response r = {.status = status, .body = body ? strdup(body) : NULL, .body_len = body ? strlen(body) : 0};
    reply_rest(sv[0], r);
    close(sv[0]);
    size_t n = 0;
    for (ssize_t got; n + 1 < cap && (got = read(sv[1], out + n, cap - n - 1)) > 0;)
        n += (size_t)got;
    out[n] = 0;
    close(sv[1]);
}

static void qr_restart_auth(const char *key)
{
    for (int variant = 0; variant < 5; ++variant) {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        char request[512], response[512];
        int n = snprintf(request, sizeof request,
                         "%s /api/qr-restart HTTP/1.0\r\nHost: localhost\r\n%s"
                         "X-Core-Key: %s\r\nContent-Length: 0\r\n\r\n",
                         variant == 4 ? "GET" : "POST",
                         variant == 1 ? "" : "X-Discord-Native: 1\r\n",
                         variant == 2 ? "wrong" : key);
        assert(write(sv[1], request, (size_t)n) == n);
        handle(sv[0], variant != 3);
        close(sv[0]);
        ssize_t got = read(sv[1], response, sizeof response - 1);
        assert(got > 0);
        response[got] = 0;
        close(sv[1]);
        assert(qr_restarts == 1);
        assert(strstr(response, variant == 0 ? "202 Accepted" : variant == 4 ? "404" : "403"));
    }
}

static void quitting_api(const char *key)
{
    const char *targets[] = {"/api/quit", "/api/state", "/api/chat", "/api/voice",
                             "/api/events?wait=20", "/api/reconnect", "/api/browser-login",
                             "/api/prefs", "/api/quit"};
    int preference = prefs_get("speaker");
    for (size_t i = 0; i < sizeof targets / sizeof *targets; ++i) {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        char request[1024], response[2048];
        int n = snprintf(request, sizeof request,
                         "%s %s HTTP/1.0\r\nHost: localhost\r\nX-Discord-Native: 1\r\n"
                         "X-Core-Key: %s\r\nContent-Length: 13\r\n\r\n{\"speaker\":4}",
                         i == 0 || i >= 5 ? "POST" : "GET", targets[i], key);
        assert(write(sv[1], request, (size_t)n) == n);
        handle(sv[0], 1);
        if (i != 0) // /api/quit closes its acknowledgement before core_quit
            close(sv[0]);
        size_t used = 0;
        for (ssize_t got; (got = read(sv[1], response + used, sizeof response - used - 1)) > 0;)
            used += (size_t)got;
        response[used] = 0;
        close(sv[1]);
        if (i == 0)
            assert(strstr(response, "200 OK") && strstr(response, "{\"ok\":true}"));
        else
            assert(strstr(response, "503 Service Unavailable") &&
                   strstr(response, "Content-Length: 17\r\n") &&
                   strstr(response, "\r\n\r\n{\"quitting\":true}"));
        assert(quit_calls == 1 && prefs_get("speaker") == preference);
    }
    // A request dispatched before quit cannot send a late normal response.
    char response[512];
    rest_reply(200, "{\"state\":\"ready\"}", response, sizeof response);
    assert(strstr(response, "503 Service Unavailable") && strstr(response, "{\"quitting\":true}"));
    assert(!strstr(response, "ready"));
}

struct quit_racer {
    int fd, forget_token, won;
    pthread_barrier_t *gate;
};

static void *race_quit(void *arg)
{
    struct quit_racer *racer = arg;
    pthread_barrier_wait(racer->gate);
    // These requests already passed handle's initial quitting check. Exercise
    // the same ownership gate used by both /api/quit and /api/signout.
    racer->won = acknowledge_quit(racer->fd);
    if (racer->won)
        core_quit(racer->forget_token);
    return NULL;
}

static void concurrent_quit(void)
{
    enum { COUNT = 3 }; // quit, sign-out, second quit
    pthread_barrier_t gate;
    pthread_t threads[COUNT];
    struct quit_racer racers[COUNT];
    int sockets[COUNT][2];
    assert(pthread_barrier_init(&gate, NULL, COUNT) == 0);
    for (int i = 0; i < COUNT; ++i) {
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets[i]) == 0);
        racers[i] = (struct quit_racer){sockets[i][0], i == 1, 0, &gate};
        assert(pthread_create(&threads[i], NULL, race_quit, &racers[i]) == 0);
    }
    int winners = 0;
    for (int i = 0; i < COUNT; ++i) {
        assert(pthread_join(threads[i], NULL) == 0);
        winners += racers[i].won;
        close(sockets[i][0]);
        char response[512];
        size_t used = 0;
        for (ssize_t got; used + 1 < sizeof response &&
             (got = read(sockets[i][1], response + used, sizeof response - used - 1)) > 0;)
            used += (size_t)got;
        response[used] = 0;
        close(sockets[i][1]);
        if (racers[i].won)
            assert(strstr(response, "200 OK") && strstr(response, "{\"ok\":true}"));
        else
            assert(strstr(response, "503 Service Unavailable") && strstr(response, "{\"quitting\":true}"));
    }
    assert(winners == 1 && atomic_load(&quit_calls) == 1);
    assert(!web_begin_quit()); // the teardown owner cannot be claimed again
    assert(pthread_barrier_destroy(&gate) == 0);
    // Isolate the next fixture; a real core never resets quitting.
    atomic_store(&quit_calls, 0);
    atomic_store(&quitting, 0);
}

// R1-5: GET /api/state?audio_ready=1 must require loopback + native header + valid core key.
static void audio_ready_auth(const char *key)
{
    struct {
        int local, native, keyed, expect;
    } cases[] = {
        {1, 0, 0, 0},
        {1, 1, 0, 0},
        {1, 0, 1, 0},
        {0, 1, 1, 0},
        {1, 1, 1, 1},
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        atomic_store(&audio_ready_calls, 0);
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        char req[512];
        int n = cases[i].keyed
            ? snprintf(req, sizeof req,
                       "GET /api/state?audio_ready=1 HTTP/1.0\r\nHost: localhost\r\n%sX-Core-Key: %s\r\n\r\n",
                       cases[i].native ? "X-Discord-Native: 1\r\n" : "", key)
            : snprintf(req, sizeof req,
                       "GET /api/state?audio_ready=1 HTTP/1.0\r\nHost: localhost\r\n%s\r\n",
                       cases[i].native ? "X-Discord-Native: 1\r\n" : "");
        assert(write(sv[1], req, (size_t)n) == n);
        handle(sv[0], cases[i].local);
        close(sv[0]);
        char resp[2048];
        ssize_t got = read(sv[1], resp, sizeof resp - 1);
        close(sv[1]);
        assert(got > 0);
        resp[got] = 0;
        assert(strstr(resp, "200 OK"));
        assert(atomic_load(&audio_ready_calls) == cases[i].expect);
    }
}

struct trickle_arg {
    int fd;
    atomic_int stop;
};

static void *trickle_sender(void *arg)
{
    struct trickle_arg *t = arg;
    const char *msg = "GET /api/state HTTP/1.0\r\nHost: localhost\r\n";
    for (size_t i = 0; msg[i] && !atomic_load(&t->stop); i++) {
        if (write(t->fd, msg + i, 1) <= 0)
            break;
        usleep(30000);
    }
    return NULL;
}

// R12-1: overall request deadline bounds slow trickle; early auth rejects before body;
// oversized Content-Length is rejected with 413.
static void request_deadline_and_bounds(const char *key)
{
    int saved_timeout = web_read_timeout_ms;
    web_read_timeout_ms = 120;
    {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        struct trickle_arg ta = {.fd = sv[1], .stop = 0};
        pthread_t th;
        assert(pthread_create(&th, NULL, trickle_sender, &ta) == 0);
        int64_t began = web_mono_ms();
        handle(sv[0], 1);
        int64_t elapsed = web_mono_ms() - began;
        atomic_store(&ta.stop, 1);
        close(sv[0]);
        assert(pthread_join(th, NULL) == 0);
        close(sv[1]);
        assert(elapsed >= 100 && elapsed < 800);
    }
    web_read_timeout_ms = 2000;
    // Unauthenticated headers with missing body must fail immediately with 403.
    {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        const char *hdr = "POST /api/send HTTP/1.0\r\nHost: localhost\r\nContent-Length: 100\r\n\r\n";
        assert(write(sv[1], hdr, strlen(hdr)) == (ssize_t)strlen(hdr));
        int64_t began = web_mono_ms();
        handle(sv[0], 1);
        int64_t elapsed = web_mono_ms() - began;
        close(sv[0]);
        char resp[512];
        ssize_t n = read(sv[1], resp, sizeof resp - 1);
        close(sv[1]);
        assert(n > 0 && elapsed < 500);
        resp[n] = 0;
        assert(strstr(resp, "403 Forbidden"));
    }
    // Oversized Content-Length must be rejected with 413 before routing.
    {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        char req[512];
        int n = snprintf(req, sizeof req,
                         "POST /api/send HTTP/1.0\r\nHost: localhost\r\nX-Discord-Native: 1\r\n"
                         "X-Core-Key: %s\r\nContent-Length: 20000\r\n\r\n", key);
        assert(write(sv[1], req, (size_t)n) == n);
        handle(sv[0], 1);
        close(sv[0]);
        char resp[512];
        ssize_t got = read(sv[1], resp, sizeof resp - 1);
        close(sv[1]);
        assert(got > 0);
        resp[got] = 0;
        assert(strstr(resp, "413 Payload Too Large"));
    }
    web_read_timeout_ms = saved_timeout;
}

struct handle_job {
    int fd;
    int local;
};

static void *run_handle_job(void *arg)
{
    struct handle_job *j = arg;
    handle(j->fd, j->local);
    return NULL;
}

// R1-7: quit drains in-flight request handlers before core_quit; signout claims
// teardown ownership before calling core_sign_out and releases it on 502 failure.
static void quit_drain_and_signout(const char *key)
{
    cJSON *ready = cJSON_Parse("{\"user\":{\"id\":\"123\",\"username\":\"Tester\"}}");
    chat_dispatch("READY", ready);
    cJSON_Delete(ready);
    chat_set_token("test-token");

    // 1. In-flight drain: quit waits until an already-entered handler finishes.
    {
        int sv_req[2], sv_quit[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv_req) == 0);
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv_quit) == 0);
        char r1[512], r2[512];
        int n1 = snprintf(r1, sizeof r1,
                          "POST /api/voice/decline HTTP/1.0\r\nHost: localhost\r\nX-Discord-Native: 1\r\n"
                          "X-Core-Key: %s\r\nContent-Length: 33\r\n\r\n{\"channel\":\"1165665327712063540\"}", key);
        int n2 = snprintf(r2, sizeof r2,
                          "POST /api/quit HTTP/1.0\r\nHost: localhost\r\nX-Discord-Native: 1\r\n"
                          "X-Core-Key: %s\r\nContent-Length: 0\r\n\r\n", key);
        assert(write(sv_req[1], r1, (size_t)n1) == n1);
        assert(write(sv_quit[1], r2, (size_t)n2) == n2);
        pthread_mutex_lock(&drain_mu);
        drain_arm = 1;
        drain_entered = 0;
        drain_release = 0;
        pthread_mutex_unlock(&drain_mu);
        struct handle_job j1 = {sv_req[0], 1}, j2 = {sv_quit[0], 1};
        pthread_t t1, t2;
        assert(pthread_create(&t1, NULL, run_handle_job, &j1) == 0);
        pthread_mutex_lock(&drain_mu);
        while (!drain_entered)
            pthread_cond_wait(&drain_cv, &drain_mu);
        pthread_mutex_unlock(&drain_mu);
        assert(pthread_create(&t2, NULL, run_handle_job, &j2) == 0);
        // Wait for /api/quit to send 200 OK; core_quit must still be waiting on t1.
        char qresp[512];
        ssize_t qn = read(sv_quit[1], qresp, sizeof qresp - 1);
        assert(qn > 0);
        qresp[qn] = 0;
        assert(strstr(qresp, "200 OK"));
        usleep(50000);
        assert(atomic_load(&quit_calls) == 0);
        pthread_mutex_lock(&drain_mu);
        drain_release = 1;
        drain_arm = 0;
        pthread_cond_broadcast(&drain_cv);
        pthread_mutex_unlock(&drain_mu);
        assert(pthread_join(t1, NULL) == 0);
        assert(pthread_join(t2, NULL) == 0);
        assert(atomic_load(&quit_calls) == 1 && atomic_load(&last_forget_token) == 0);
        close(sv_req[0]);
        close(sv_req[1]);
        close(sv_quit[1]);
        atomic_store(&quit_calls, 0);
        atomic_store(&quitting, 0);
    }

    // Same gate used when control_loop loses its listening port during sign-out.
    assert(web_begin_signout());
    assert(!web_begin_quit());
    assert(web_finish_signout(0) && atomic_load(&quitting) == QUIT_ACTIVE);
    atomic_store(&quitting, QUIT_NONE);
    assert(web_begin_signout());
    assert(!web_finish_signout(0) && atomic_load(&quitting) == QUIT_NONE);

    // 2. Signout retains teardown ownership; a concurrent quit survives logout failure.
    for (int succeed = 0; succeed <= 1; succeed++) {
        int sv_so[2], sv_q[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv_so) == 0);
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv_q) == 0);
        char r_so[512], r_q[512];
        int n_so = snprintf(r_so, sizeof r_so,
                            "POST /api/signout HTTP/1.0\r\nHost: localhost\r\nX-Discord-Native: 1\r\n"
                            "X-Core-Key: %s\r\nContent-Length: 0\r\n\r\n", key);
        int n_q = snprintf(r_q, sizeof r_q,
                           "POST /api/quit HTTP/1.0\r\nHost: localhost\r\nX-Discord-Native: 1\r\n"
                           "X-Core-Key: %s\r\nContent-Length: 0\r\n\r\n", key);
        assert(write(sv_so[1], r_so, (size_t)n_so) == n_so);
        assert(write(sv_q[1], r_q, (size_t)n_q) == n_q);
        pthread_mutex_lock(&signout_mu);
        signout_arm = 1;
        signout_entered = 0;
        signout_release = 0;
        signout_rc = succeed ? 0 : -1;
        pthread_mutex_unlock(&signout_mu);
        struct handle_job j_so = {sv_so[0], 1};
        pthread_t t_so;
        assert(pthread_create(&t_so, NULL, run_handle_job, &j_so) == 0);
        pthread_mutex_lock(&signout_mu);
        while (!signout_entered)
            pthread_cond_wait(&signout_cv, &signout_mu);
        pthread_mutex_unlock(&signout_mu);
        // Concurrent /api/quit during core_sign_out must fail with 503 and not run core_quit(0).
        handle(sv_q[0], 1);
        close(sv_q[0]);
        char qresp[512];
        ssize_t qn = read(sv_q[1], qresp, sizeof qresp - 1);
        close(sv_q[1]);
        assert(qn > 0);
        qresp[qn] = 0;
        assert(strstr(qresp, "503 Service Unavailable") && atomic_load(&quit_calls) == 0);
        pthread_mutex_lock(&signout_mu);
        signout_release = 1;
        signout_arm = 0;
        pthread_cond_broadcast(&signout_cv);
        pthread_mutex_unlock(&signout_mu);
        assert(pthread_join(t_so, NULL) == 0);
        char sresp[512];
        ssize_t sn = read(sv_so[1], sresp, sizeof sresp - 1);
        close(sv_so[1]);
        assert(sn > 0);
        sresp[sn] = 0;
        if (!succeed) {
            assert(strstr(sresp, "503 Service Unavailable") && atomic_load(&quit_calls) == 1);
            assert(atomic_load(&quitting) == QUIT_ACTIVE && atomic_load(&last_forget_token) == 0);
            atomic_store(&quit_calls, 0);
            atomic_store(&quitting, 0);
        } else {
            assert(strstr(sresp, "200 OK") && atomic_load(&quit_calls) == 1 && atomic_load(&last_forget_token) == 1);
            atomic_store(&quit_calls, 0);
            atomic_store(&quitting, 0);
        }
    }
    chat_set_token("");
    chat_reset();
}

int main(void)
{
    // Replies may land on a socketpair end the test already closed (R20-11); the core ignores SIGPIPE too.
    signal(SIGPIPE, SIG_IGN);
    bluetooth_power();
    decline_call();
    effective_owner_json();
    remoteplay_dummy_api();
    usb_prefs_api();
    assert(is_id("1165665327712063540") && !is_id("") && !is_id("12a") && !is_id("1/../2"));
    assert(!is_id("123456789012345678901234")); // 24 digits: longer than any snowflake

    char v[32];
    assert(query_get("channel=11&guild=22", "guild", v, sizeof v) == 0 && strcmp(v, "22") == 0);
    assert(query_get("channel=11&guild=22", "channel", v, sizeof v) == 0 && strcmp(v, "11") == 0);
    assert(query_get("xchannel=1", "channel", v, sizeof v) == -1); // whole keys only
    assert(query_get("v=", "v", v, sizeof v) == 0 && !v[0]);
    assert(query_get("a=1", "b", v, sizeof v) == -1 && query_get(NULL, "a", v, sizeof v) == -1);
    assert(query_get("a=0123456789", "a", v, 4) == -1); // too long for out: refused, not cut

    char s[64] = "https%3A%2F%2Fcdn.discordapp.com%2Fa+b%25";
    url_decode(s);
    assert(strcmp(s, "https://cdn.discordapp.com/a b%") == 0);
    strcpy(s, "end%4");
    url_decode(s); // a cut escape stays as it is
    assert(strcmp(s, "end%4") == 0);

    assert(allowed("https://cdn.discordapp.com/avatars/1/a.png"));
    assert(allowed("https://media.discordapp.net/attachments/1/2/x.png?format=png"));
    assert(allowed("https://images-ext-1.discordapp.net/external/abc"));
    assert(allowed("https://cdn.jsdelivr.net/gh/jdecked/twemoji@15/assets/72x72/1f600.png"));
    assert(!allowed("https://cdn.jsdelivr.net/gh/someone/else@1/x.png"));       // that project only
    assert(!allowed("https://cdn.jsdelivr.net/gh/jdecked/twemoji@15/../../x")); // no climbing out
    assert(!allowed("https://cdn.discordapp.com.evil.example/x"));
    assert(!allowed("https://evil.example/cdn.discordapp.com/x"));
    assert(!allowed("https://images-ext-1.discordapp.net.evil.example/x"));
    assert(!allowed("http://cdn.discordapp.com/x"));              // TLS only
    assert(!allowed("https://cdn.discordapp.com/x\r\nHost: evil")); // no extra headers
    assert(!allowed("https://cdn.discordapp.com/x y"));

    char out[512];
    rest_reply(200, "{\"id\":\"1\"}", out, sizeof out);
    assert(strstr(out, "200 OK") && strstr(out, "{\"status\":200,\"body\":{\"id\":\"1\"}}"));
    rest_reply(502, "<html>Bad gateway</html>", out, sizeof out); // a proxy's page: status kept, body null
    assert(strstr(out, "{\"status\":502,\"body\":null}"));
    rest_reply(-1, NULL, out, sizeof out); // no answer at all
    assert(strstr(out, "{\"status\":-1,\"body\":null}"));

    // The key: none passes before the core made one, then only its 64 characters as a header.
#define REQ_FMT "POST /api/send HTTP/1.0\r\nX-Core-Key: %s\r\nContent-Length: 0\r\n\r\n"
    char req[256];
    snprintf(req, sizeof req, REQ_FMT, "");
    assert(!key_header_ok(req, strstr(req, "\r\n\r\n") + 4) && !core_key_ok("", 0));
    unsigned char raw[32];
    for (int i = 0; i < 32; i++)
        raw[i] = (unsigned char)(i * 37 + 5);
    char dir[] = "/tmp/web-test-XXXXXX";
    assert(mkdtemp(dir));
    assert(core_key_make(dir, raw) == 0);
    char path[64], disk[CORE_KEY_LEN + 1] = "";
    snprintf(path, sizeof path, "%s/control.key", dir);
    struct stat st;
    assert(stat(path, &st) == 0 && (st.st_mode & 0777) == 0644 && st.st_size == CORE_KEY_LEN);
    FILE *f = fopen(path, "r");
    assert(f && fread(disk, 1, CORE_KEY_LEN, f) == CORE_KEY_LEN);
    fclose(f);
    unlink(path);
    core_key_keep(); // a reinstall took the file: written again
    assert(stat(path, &st) == 0 && st.st_size == CORE_KEY_LEN);
    unlink(path);
    rmdir(dir);
    core_key_keep(); // removed directory: public state must explain the failed key write
    assert(*core_key_error());
    char *key_state = status_json(0, NULL);
    assert(strstr(key_state, "\"key_error\""));
    assert(!strstr(key_state, disk));
    free(key_state);
    assert(strncmp(disk, "05", 2) == 0); // hex of raw[0]
    snprintf(req, sizeof req, REQ_FMT, disk);
    assert(key_header_ok(req, strstr(req, "\r\n\r\n") + 4));
    char wrong[CORE_KEY_LEN + 1];
    memcpy(wrong, disk, sizeof wrong);
    wrong[CORE_KEY_LEN - 1] ^= 1;
    snprintf(req, sizeof req, REQ_FMT, wrong);
    assert(!key_header_ok(req, strstr(req, "\r\n\r\n") + 4));
    wrong[CORE_KEY_LEN - 1] = 0; // one short
    snprintf(req, sizeof req, REQ_FMT, wrong);
    assert(!key_header_ok(req, strstr(req, "\r\n\r\n") + 4));
    snprintf(req, sizeof req, "POST /api/send HTTP/1.0\r\nX-Core-Key: %sx\r\n\r\n", disk); // one long
    assert(!key_header_ok(req, strstr(req, "\r\n\r\n") + 4));
    snprintf(req, sizeof req, "POST /api/send HTTP/1.0\r\nContent-Length: 77\r\n\r\n\r\nX-Core-Key: %s\r\n", disk);
    assert(!key_header_ok(req, strstr(req, "\r\n\r\n") + 4)); // in the body: not a header
    assert(core_key_ok(disk, CORE_KEY_LEN) && !core_key_ok(disk, CORE_KEY_LEN - 1));

    qr_restart_auth(disk);
    relay_api(disk);
    audio_ready_auth(disk);
    request_deadline_and_bounds(disk);
    quit_drain_and_signout(disk);

    // /api/state is open: the login QR only goes to the key holder.
    status_state("login");
    status_qr("https://discord.com/ra/test");
    char *state = status_json(0, NULL);
    assert(!strstr(state, "\"qr"));
    free(state);
    state = status_json(1, NULL);
    assert(strstr(state, "\"qr_url\":\"https://discord.com/ra/test\""));
    free(state);
    // R12-3: a FIFO at param.json must not block status_reinstall_init / read_title.
    {
        char fdir[] = "/tmp/web-fifo-XXXXXX";
        assert(mkdtemp(fdir));
        char fifo[256];
        snprintf(fifo, sizeof fifo, "%s/param.json", fdir);
        assert(mkfifo(fifo, 0600) == 0);
        alarm(2);
        status_reinstall_init(fifo, fifo, 0);
        char *sj = status_json(0, NULL);
        alarm(0);
        assert(sj && strstr(sj, "\"reinstall_needed\":false"));
        free(sj);
        status_reinstall_init(NULL, NULL, 0);
        assert(unlink(fifo) == 0 && rmdir(fdir) == 0);
    }
    concurrent_quit();
    quitting_api(disk);
    puts("web: ids, queries, decoding, image allowlist, REST replies, core key, USB inventory, integer prefs API, protected relay pick, status, concurrent quit ownership and quitting replies passed");
    return 0;
}
