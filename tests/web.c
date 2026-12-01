// SPDX-License-Identifier: AGPL-3.0-or-later
// The control API's request helpers (src/web.c, included for its statics): ids, query
// strings, %-decoding, the image proxy's allowlist, the REST reply wrapper and the core key.
#define http_request web_http_request
#define vau_routes web_routes
#define usb_headset_devices web_usb_devices
#include "../src/web.c"
#undef http_request
#undef vau_routes
#undef usb_headset_devices

#include <assert.h>
#include <sys/stat.h>

http_response http_request(const char *, const char *, const char *, const char *);
static int declining, decline_requests;
http_response web_http_request(const char *method, const char *path, const char *json, const char *token)
{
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

// main.c's, which this test does not link.
int core_sign_out(void)
{
    return -1;
}
static atomic_int quit_calls;
void core_quit(int forget_token)
{
    assert(atomic_load(&quitting)); // published before teardown begins
    atomic_fetch_add(&quit_calls, 1);
    (void)forget_token;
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

int main(void)
{
    decline_call();
    effective_owner_json();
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

    relay_api(disk);

    // /api/state is open: the login QR only goes to the key holder.
    status_state("login");
    status_qr("https://discord.com/ra/test");
    char *state = status_json(0, NULL);
    assert(!strstr(state, "\"qr"));
    free(state);
    state = status_json(1, NULL);
    assert(strstr(state, "\"qr_url\":\"https://discord.com/ra/test\""));
    free(state);
    concurrent_quit();
    quitting_api(disk);
    puts("web: ids, queries, decoding, image allowlist, REST replies, core key, USB inventory, integer prefs API, protected relay pick, status, concurrent quit ownership and quitting replies passed");
    return 0;
}
