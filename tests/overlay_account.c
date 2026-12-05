// SPDX-License-Identifier: AGPL-3.0-or-later
// Host regression tests for overlay account-switch isolation (R8-2):
// overlay_account_reset() clears chat/mentions state, invalidates in-flight fetch jobs
// via account generation, and makes the inbox mentions fetch restartable for the next user.
#include <stdio.h>
static FILE *shutdown_test_fopen(const char *path, const char *mode);
static size_t token_test_fwrite(const void *ptr, size_t size, size_t n, FILE *f);
static int token_test_fclose(FILE *f);
static int token_test_rename(const char *from, const char *to);
#define fopen shutdown_test_fopen
#define fwrite token_test_fwrite
#define fclose token_test_fclose
#define rename token_test_rename
#define OVERLAY_ACCOUNT_TEST
#include "../src/overlay.c"
#undef fopen
#undef fwrite
#undef fclose
#undef rename

#include <assert.h>
#include <stdarg.h>

// Stall inside the production write, not on the shutdown signalling mutex.
static _Atomic int stall_write, write_entered, allow_write, shutdown_done;
static int token_write_fault, token_close_fault, token_rename_fault;
static char token_visible_path[320];
static size_t token_test_fwrite(const void *ptr, size_t size, size_t n, FILE *f)
{
    if (token_visible_path[0]) {
        unsigned char old[8];
        FILE *visible = fopen(token_visible_path, "rb");
        assert(visible && fread(old, 1, sizeof old, visible) == sizeof old);
        assert(fclose(visible) == 0 && !memcmp(old, "OLDTOKEN", 8));
    }
    if (token_write_fault)
        return fwrite(ptr, size, n ? n - 1 : 0, f);
    return fwrite(ptr, size, n, f);
}
static int token_test_fclose(FILE *f)
{
    const int rc = fclose(f);
    return token_close_fault ? EOF : rc;
}
static int token_test_rename(const char *from, const char *to)
{
    if (token_rename_fault) {
        errno = EIO;
        return -1;
    }
    return rename(from, to);
}
static FILE *shutdown_test_fopen(const char *path, const char *mode)
{
    if (stall_write && strstr(path, "/text.tmp")) {
        write_entered = 1;
        while (!allow_write)
            usleep(1000);
    }
    return fopen(path, mode);
}
static void *stalled_writer(void *arg)
{
    (void)write_line_live_to(arg, "live");
    return NULL;
}
static void *stop_during_write(void *arg)
{
    overlay_stop_workers(arg);
    shutdown_done = 1;
    return NULL;
}

static char fake_me[24];
static char fake_token[256];
static int fake_http_status = 200;
static const char *fake_http_body = "[]";
static _Atomic int fake_http_calls = 0;
static char fake_http_last_token[256], fake_http_last_path[128];
static int fake_reset_during_http = 0;
static int fake_long_place = 0;
static void (*fake_msg_sink)(const char *type, cJSON *d, int mention) = NULL;
static int fake_sink_sets = 0;
static void (*fake_http_hook)(void) = NULL;

void log_printf(const char *fmt, ...)
{
    (void)fmt;
}

void chat_set_message_sink(void (*sink)(const char *type, cJSON *d, int mention))
{
    fake_msg_sink = sink;
    if (sink)
        fake_sink_sets++;
}

int chat_me_id(char *out, size_t cap)
{
    if (!fake_me[0])
        return 0;
    snprintf(out, cap, "%s", fake_me);
    return 1;
}

void chat_token(char *out, size_t cap)
{
    snprintf(out, cap, "%s", fake_token);
}

void chat_set_token(const char *token)
{
    snprintf(fake_token, sizeof fake_token, "%s", token);
}

int chat_place_of(const char *channel_id, chat_place *out)
{
    memset(out, 0, sizeof *out);
    if (fake_long_place) {
        memset(out->server, 'S', sizeof out->server - 1);
        memset(out->name, 'C', sizeof out->name - 1);
        return 1;
    }
    snprintf(out->server, sizeof out->server, "Guild");
    snprintf(out->name, sizeof out->name, "chan-%s", channel_id);
    return 1;
}

// R20-17: deterministic paged tree adapter; selection uses production core logic.
int chat_target_page(const char *context, const char *fallback, int offset,
                     chat_target *out, int cap, int *total)
{
    (void)context; (void)fallback;
    *total = 6;
    int n = 0;
    for (int i = offset; i < 6 && n < cap; i++, n++) {
        out[n].readonly = i == 2;
        snprintf(out[n].chan, sizeof out[n].chan, "%d", 800 + i);
        snprintf(out[n].title, sizeof out[n].title, "#chat-%d", i);
        snprintf(out[n].sub, sizeof out[n].sub, "Server");
    }
    return n;
}

int chat_msg_read(cJSON *m, chat_msg *out)
{
    const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(m, "id"));
    const char *chan = cJSON_GetStringValue(cJSON_GetObjectItem(m, "channel_id"));
    const char *content = cJSON_GetStringValue(cJSON_GetObjectItem(m, "content"));
    if (!id || !chan || !content)
        return 0;
    memset(out, 0, sizeof *out);
    snprintf(out->id, sizeof out->id, "%s", id);
    snprintf(out->channel, sizeof out->channel, "%s", chan);
    snprintf(out->author, sizeof out->author, "99");
    snprintf(out->name, sizeof out->name, "Sender");
    snprintf(out->text, sizeof out->text, "%s", content);
    out->at = 1700000000;
    return 1;
}

http_response http_request(const char *method, const char *path, const char *json, const char *token)
{
    (void)method;
    snprintf(fake_http_last_path, sizeof fake_http_last_path, "%s", path);
    (void)json;
    fake_http_calls++;
    snprintf(fake_http_last_token, sizeof fake_http_last_token, "%s", token ? token : "");
    if (fake_reset_during_http) {
        fake_reset_during_http = 0;
        overlay_account_reset();
    }
    if (fake_http_hook) {
        void (*hook)(void) = fake_http_hook;
        fake_http_hook = NULL;
        hook();
    }
    http_response r = {fake_http_status, NULL, 0};
    if (fake_http_body) {
        r.body_len = strlen(fake_http_body);
        r.body = malloc(r.body_len + 1);
        assert(r.body);
        memcpy(r.body, fake_http_body, r.body_len + 1);
    }
    return r;
}

char *chat_message_json(const char *channel, const char *text, const char *nonce,
                        const char *sticker, const char *reply)
{
    (void)channel; (void)nonce; (void)sticker; (void)reply;
    return strdup(text);
}

static void run_fetch(const char *chan, const char *around, uint64_t gen)
{
    fetch_job *job = calloc(1, sizeof *job);
    assert(job);
    snprintf(job->chan, sizeof job->chan, "%s", chan);
    snprintf(job->around, sizeof job->around, "%s", around);
    job->gen = gen;
    pthread_mutex_lock(&chat_mu);
    if (gen == account_gen) {
        job->seq = ++fetch_seq;
        fetch_busy = 1;
        snprintf(fetch_chan, sizeof fetch_chan, "%s", chan);
        snprintf(fetch_around, sizeof fetch_around, "%s", around);
        fetch_nlive = 0;
        fetch_changes_clear();
    }
    pthread_mutex_unlock(&chat_mu);
    fetch_thread(job);
}

static void inject_live_msg_during_fetch(void)
{
    cJSON *ev = cJSON_Parse("{\"id\":\"505\",\"channel_id\":\"910\",\"content\":\"arrived mid-fetch\"}");
    assert(ev);
    on_message("MESSAGE_CREATE", ev, 0);
    cJSON_Delete(ev);
}

static void inject_snapshot_changes(void)
{
    static const char *const events[] = {
        "{\"id\":\"501\",\"channel_id\":\"910\"}",
        "{\"id\":\"502\",\"channel_id\":\"910\",\"content\":\"edited once\"}",
        "{\"id\":\"502\",\"channel_id\":\"910\",\"content\":\"edited twice\"}",
        "{\"id\":\"503\",\"channel_id\":\"910\",\"content\":\"deleted live\"}",
        "{\"id\":\"503\",\"channel_id\":\"910\"}"
    };
    for (size_t i = 0; i < sizeof events / sizeof *events; i++) {
        cJSON *event = cJSON_Parse(events[i]);
        assert(event);
        on_message(i == 0 || i == 4 ? "MESSAGE_DELETE" : i == 3 ? "MESSAGE_CREATE" : "MESSAGE_UPDATE", event, 0);
        cJSON_Delete(event);
    }
    // More deletions than the visible message limit must not evict earlier tombstones.
    for (int i = 0; i < OVERLAY_MSGS + 1; i++) {
        char json[96];
        snprintf(json, sizeof json, "{\"id\":\"%d\",\"channel_id\":\"910\"}", 1000 + i);
        cJSON *event = cJSON_Parse(json);
        assert(event);
        on_message("MESSAGE_DELETE", event, 0);
        cJSON_Delete(event);
    }
}

static void switch_channel_during_fetch(void)
{
    open_chat("920 921");
}

static int fail_create_on_call = 0, create_attempt = 0;
static int fault_thread_create(pthread_t *t, const pthread_attr_t *attr, void *(*fn)(void *), void *arg)
{
    if (++create_attempt == fail_create_on_call)
        return EAGAIN;
    return pthread_create(t, attr, fn, arg);
}

static char shutdown_test_dir[128];
static void *test_feed_worker(void *arg)
{
    (void)arg;
    while (!feed_wait_ms(1))
        (void)write_line_live_to(shutdown_test_dir, "3|c1|o|0||0||||||");
    feed_mark_exited(&feed_exited);
    return NULL;
}
static void *test_avatar_worker(void *arg)
{
    (void)arg;
    while (!feed_wait_ms(5)) {}
    feed_mark_exited(&avatar_exited);
    return NULL;
}
static void *test_mentions_worker(void *arg)
{
    (void)arg;
    while (!feed_wait_ms(5)) {}
    feed_mark_exited(&mentions_exited);
    return NULL;
}

static pthread_mutex_t post_gate_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t post_gate_cv = PTHREAD_COND_INITIALIZER;
static int post_gate_blocked = 0, post_gate_entered = 0;
static void block_first_post(void)
{
    pthread_mutex_lock(&post_gate_mu);
    post_gate_entered = 1;
    pthread_cond_broadcast(&post_gate_cv);
    while (post_gate_blocked)
        pthread_cond_wait(&post_gate_cv, &post_gate_mu);
    pthread_mutex_unlock(&post_gate_mu);
}

static int lc_launch_calls, lc_stop_calls, lc_reload_calls, lc_notify_calls;
static int lc_up_state, lc_outdated_state, lc_reload_return, lc_reload_outcome;
static void lc_reset_fakes(int up)
{
    lc_launch_calls = lc_stop_calls = lc_reload_calls = lc_notify_calls = 0;
    lc_up_state = up;
    lc_outdated_state = lc_reload_return = lc_reload_outcome = 0;
}
static int lc_fake_launch(void) { lc_launch_calls++; return 1; }
static void lc_fake_stop(void) { lc_stop_calls++; }
static int lc_fake_reload(void) { lc_reload_calls++; return lc_reload_return; }
static int lc_fake_reload_result(void)
{
    const int result = lc_reload_outcome;
    lc_reload_outcome = 0;
    return result;
}
static int lc_fake_running(void) { return lc_up_state; }
static int lc_fake_outdated(void) { return lc_outdated_state; }
static void lc_fake_notify(const char *title, const char *body)
{
    assert(title && body && strstr(body, "5 seconds"));
    lc_notify_calls++;
}
static const overlay_lifecycle_ops lc_ops = {
    .launch = lc_fake_launch,
    .stop_service = lc_fake_stop,
    .reload = lc_fake_reload,
    .reload_result = lc_fake_reload_result,
    .running = lc_fake_running,
    .outdated = lc_fake_outdated,
    .notify = lc_fake_notify,
};

int main(void)
{
    // 1. User A signs in, opens a channel, receives a live mention, fetches messages & inbox mentions.
    snprintf(fake_me, sizeof fake_me, "1001");
    snprintf(fake_token, sizeof fake_token, "tokA");
    overlay_note_channel("500");
    open_chat("600 601");
    assert(strcmp(app_chan, "500") == 0);
    assert(strcmp(open_chan, "600") == 0 && strcmp(open_focus, "601") == 0);
    // Explicit overlay selection survives app navigation and all call transitions.
    const char *target, *around;
    overlay_note_channel("501");
    chat_call_channel_locked("700");
    current_chat_target_locked(&target, &around);
    assert(!strcmp(target, "600") && !strcmp(around, "601"));
    chat_call_channel_locked("");
    current_chat_target_locked(&target, &around);
    assert(!strcmp(target, "600"));
    open_chat("602 0"); // Chat-list Open chat (no focused message).
    chat_call_channel_locked("701");
    current_chat_target_locked(&target, &around);
    assert(!strcmp(target, "602"));
    chat_back();
    current_chat_target_locked(&target, &around);
    assert(!strcmp(target, "701") && !around[0]);
    chat_call_channel_locked("");
    current_chat_target_locked(&target, &around);
    assert(!strcmp(target, "501"));
    // R20-16: reader requests reject malformed/oversized IDs and can be retired.
    read_mention("901");assert(!strcmp(chat_state.reader_id, "901"));
    read_mention("bad/id");read_mention("123456789012345678901234");
    assert(!strcmp(chat_state.reader_id, "901"));
    read_mention("0");assert(!chat_state.reader_id[0]);
    chat_state.unseen = 2;read_mention("901");assert(!chat_state.unseen);
    open_chat("600 601");assert(!chat_state.reader_id[0]);chat_back();
    // R20-17: only advertised destinations select; choice survives app/call changes.
    targets_page(0);
    assert(chat_state.ntargets == 4 && chat_state.target_total == 6 && chat_state.targets_loaded);
    pick_target("999"); assert(!open_chan[0]);
    pick_target("802");assert(!open_chan[0]); // read-only row cannot become a send target
    pick_target("801");
    assert(!strcmp(open_chan, "801") && !open_focus[0]);
    overlay_note_channel("501");chat_call_channel_locked("702");
    current_chat_target_locked(&target, &around);
    assert(!strcmp(target, "801") && !around[0]);
    targets_page(4);
    assert(chat_state.ntargets == 2 && chat_state.target_offset == 4);
    pick_target("800"); assert(!strcmp(open_chan, "801")); // not on displayed page
    pick_target("805"); assert(!strcmp(open_chan, "805") && !open_focus[0]);
    targets_page(100);
    assert(chat_state.target_offset == 4 && chat_state.ntargets == 2);
    const int page_revision = chat_state.target_rev;
    targets_page(-4);targets_page(1);assert(chat_state.target_rev == page_revision);
    pick_target("");pick_target("bad/id");pick_target("123456789012345678901234");
    assert(!strcmp(open_chan, "805"));
    snprintf(chat_chan, sizeof chat_chan, "805");snprintf(loaded_focus, sizeof loaded_focus, "901");
    read_mention("901");pick_target("805");
    assert(!open_focus[0] && !strcmp(loaded_focus, "901") && !chat_state.reader_id[0]);
    current_chat_target_locked(&target, &around);
    assert(strcmp(around, loaded_focus)); // production chat_tick must fetch latest again
    read_mention("901");chat_back();assert(!chat_state.reader_id[0]);
    current_chat_target_locked(&target, &around);assert(!strcmp(target, "702"));
    chat_call_channel_locked("");
    open_chat("600 601");

    chat_place destination = {0};
    snprintf(destination.name, sizeof destination.name, "General");
    char destination_title[72];
    chat_destination_title(destination_title, sizeof destination_title, &destination, "700");
    assert(!strcmp(destination_title, "#General"));
    destination.voice = 1;
    chat_destination_title(destination_title, sizeof destination_title, &destination, "700");
    assert(!strcmp(destination_title, "General (voice)"));
    chat_destination_title(destination_title, sizeof destination_title, NULL, "700");
    assert(!strcmp(destination_title, "Channel 700"));

    // Overlong 24-digit ids must be rejected rather than truncated.
    open_chat("123456789012345678901234 601");
    open_chat("600 123456789012345678901234");
    assert(strcmp(open_chan, "600") == 0 && strcmp(open_focus, "601") == 0);
    // Max-length server + channel names must fit in overlay_mention.place without truncation.
    fake_long_place = 1;
    chat_msg long_m;
    overlay_mention long_men;
    memset(&long_m, 0, sizeof long_m);
    snprintf(long_m.id, sizeof long_m.id, "99");
    snprintf(long_m.channel, sizeof long_m.channel, "999");
    to_mention(&long_m, &long_men);
    assert(strlen(long_men.place) == 63 + 4 + 1 + 63);
    fake_long_place = 0;

    fake_http_status = 200;
    fake_http_body = "[{\"id\":\"11\",\"channel_id\":\"600\",\"content\":\"user A secret\"}]";
    fetch_busy = 1;
    const uint64_t gen_a = account_gen;
    run_fetch("600", "601", gen_a);
    assert(fetch_busy == 0);
    assert(strcmp(chat_chan, "600") == 0 && strcmp(loaded_focus, "601") == 0);
    assert(chat_state.nmsg == 1 && strcmp(chat_state.msgs[0].text, "user A secret") == 0);

    cJSON *live = cJSON_Parse("{\"id\":\"12\",\"channel_id\":\"600\",\"content\":\"user A live ping\"}");
    assert(live);
    on_message("MESSAGE_CREATE", live, 1);
    cJSON_Delete(live);
    assert(chat_state.nmsg == 2 && chat_state.nmen == 1 && chat_state.unseen == 1);

    fake_http_body = "[{\"id\":\"13\",\"channel_id\":\"600\",\"content\":\"user A inbox mention\"}]";
    uint64_t checked = 0;
    assert(mentions_step(&checked) == 1 && checked == gen_a);
    assert(chat_state.nmen == 2 && strcmp(fake_http_last_token, "tokA") == 0);
    // Already fetched for User A: repeated poll does not re-hit HTTP.
    const int calls_after_a = fake_http_calls;
    assert(mentions_step(&checked) == 1 && fake_http_calls == calls_after_a);

    // 2. Console switches user: overlay_account_reset() clears all User A state & bumps rev/gen.
    const int rev_before = open_rev;
    const int revision_before_reset = chat_state.target_rev;
    overlay_account_reset();
    assert(chat_state.target_rev != revision_before_reset && chat_state.account_epoch > 0);
    assert(!chat_state.targets_loaded && !chat_state.reader_id[0]);
    assert(account_gen == gen_a + 1);
    assert(open_rev == rev_before + 1);
    assert(chat_state.nmsg == 0 && chat_state.nmen == 0 && chat_state.unseen == 0);
    assert(chat_chan[0] == 0 && loaded_focus[0] == 0);
    assert(app_chan[0] == 0 && open_chan[0] == 0 && open_focus[0] == 0);
    assert(fail_chan[0] == 0 && fail_at == 0 && fetch_busy == 0);

    // Controller handback can block before chat_reset(): the old identity and inbox remain,
    // but neither mentions polling nor a new-generation call-channel job may use its token.
    assert(fake_token[0] == 0 && strcmp(fake_me, "1001") == 0);
    const int calls_before_handback = fake_http_calls;
    assert(mentions_step(&checked) == 0);
    run_fetch("600", "", account_gen);
    assert(fake_http_calls == calls_before_handback);
    assert(chat_state.nmsg == 0 && chat_state.nmen == 0 && chat_chan[0] == 0);
    assert(mentions_done_gen != account_gen);

    // 3. Stale in-flight fetch jobs from User A (both success and error) must be discarded and
    //    must not clear User B's fetch_busy or populate User B's state.
    chat_set_token("tokB-pending");
    fetch_busy = 1;
    fake_http_status = 200;
    fake_http_body = "[{\"id\":\"14\",\"channel_id\":\"600\",\"content\":\"stale user A leak\"}]";
    run_fetch("600", "", gen_a);
    assert(fetch_busy == 1);
    assert(chat_state.nmsg == 0 && chat_chan[0] == 0);

    fake_http_status = 500;
    fake_http_body = "";
    run_fetch("600", "", gen_a);
    assert(fetch_busy == 1 && fail_chan[0] == 0);
    fetch_busy = 0;

    // 4. An inbox mentions fetch interrupted mid-HTTP by another user switch must discard its
    //    results and leave mentions un-fetched for the new generation.
    fake_http_status = 200;
    fake_http_body = "[{\"id\":\"15\",\"channel_id\":\"700\",\"content\":\"stale mention mid-switch\"}]";
    chat_set_token("tok-interrupted");
    fake_reset_during_http = 1;
    assert(mentions_step(&checked) == 0);
    assert(chat_state.nmen == 0);
    assert(mentions_done_gen != account_gen);

    // 5. User B signs in: mentions fetch runs again for User B and sees only User B's mentions.
    snprintf(fake_me, sizeof fake_me, "2002");
    snprintf(fake_token, sizeof fake_token, "tokB");
    fake_http_body = "[{\"id\":\"21\",\"channel_id\":\"800\",\"content\":\"user B mention\"}]";
    const uint64_t gen_b = account_gen;
    assert(mentions_step(&checked) == 1 && checked == gen_b);
    assert(strcmp(fake_http_last_token, "tokB") == 0);
    assert(chat_state.nmen == 1 && strcmp(chat_state.men[0].id, "21") == 0 &&
           strcmp(chat_state.men[0].text, "user B mention") == 0);

    // Already fetched for User B, then restartable again after another switch.
    const int calls_after_b = fake_http_calls;
    assert(mentions_step(&checked) == 1 && fake_http_calls == calls_after_b);
    overlay_account_reset();
    assert(chat_state.nmen == 0 && mentions_done_gen != account_gen);

    // A queued message from A cannot be admitted with B's token.
    snprintf(fake_token, sizeof fake_token, "tokA");
    outgoing *pending = outgoing_new("600", "A secret");
    assert(pending);
    overlay_account_reset();
    snprintf(fake_token, sizeof fake_token, "tokB");
    const int posts = fake_http_calls;
    post_thread(pending);
    assert(fake_http_calls == posts);
    pending = outgoing_new("800", "B message");
    assert(pending);
    // Change the live credential without changing generation: the worker must
    // still use the credential captured when this message was queued.
    snprintf(fake_token, sizeof fake_token, "tokC");
    post_thread(pending);
    assert(fake_http_calls == posts + 1 && strcmp(fake_http_last_token, "tokB") == 0);

    // Outbox destination remains authoritative even if fallback changes before POST.
    send_text("bound message", "800");
    assert(post_count == 1);
    pending = post_q[post_head];
    post_count = post_head = 0;
    overlay_note_channel("999");
    chat_call_channel_locked("998");
    post_thread(pending);
    assert(!strcmp(fake_http_last_path, "/channels/800/messages"));
    const int bound_posts = fake_http_calls;
    send_text("no implicit call target", "");
    assert(fake_http_calls == bound_posts && post_count == 0);
    assert(strstr(chat_state.send_error, "no destination"));
    fake_http_status = 403;
    post_thread(outgoing_new("800", "rejected"));
    assert(strstr(chat_state.send_error, "HTTP 403") && strstr(chat_state.send_error, "800"));
    char error_feed[OVERLAY_FEED_MAX];
    overlay_chat_feed(error_feed, sizeof error_feed, &chat_state, 0);
    assert(strstr(error_feed, "Send failed: HTTP 403 (channel 800)"));
    fake_http_status = 0;
    post_thread(outgoing_new("800", "transport failure"));
    assert(strstr(chat_state.send_error, "request failed"));
    overlay_account_reset();
    snprintf(fake_token, sizeof fake_token, "tokB");
    fake_http_status = 201;
    post_thread(outgoing_new("800", "created"));
    assert(!chat_state.send_error[0]);
    fake_http_status = 200;

    // No signed-in token: neither enqueue nor worker admission may POST.
    fake_token[0] = 0;
    const int unauth_posts = fake_http_calls;
    assert(outgoing_new("800", "unsigned message") == NULL);
    snprintf(fake_token, sizeof fake_token, "tokB");
    pending = outgoing_new("800", "empty worker token");
    assert(pending);
    pending->token[0] = 0;
    post_thread(pending);
    assert(fake_http_calls == unauth_posts);

    // Silence unused-function warnings for static command helpers under -Werror.
    chat_back();
    mentions_seen();

    // 6. R8-10: REST fetch merges live gateway messages arriving during the fetch instead of dropping them.
    {
        overlay_account_reset();
        snprintf(fake_token, sizeof fake_token, "tokM");
        overlay_note_channel("910");
        const uint64_t gen = account_gen;
        // Case A: channel 910 not yet loaded; message arrives into fetch_live while fetch is in flight.
        pthread_mutex_lock(&chat_mu);
        fetch_busy = 1;
        fetch_seq++;
        snprintf(fetch_chan, sizeof fetch_chan, "910");
        fetch_around[0] = 0;
        fetch_nlive = 0;
        const uint64_t seq = fetch_seq;
        pthread_mutex_unlock(&chat_mu);
        fake_http_status = 200;
        fake_http_body = "[{\"id\":\"502\",\"channel_id\":\"910\",\"content\":\"rest newer\"},"
                         "{\"id\":\"501\",\"channel_id\":\"910\",\"content\":\"rest older\"}]";
        fake_http_hook = inject_live_msg_during_fetch;
        fetch_job *job = calloc(1, sizeof *job);
        assert(job);
        snprintf(job->chan, sizeof job->chan, "910");
        job->gen = gen;
        job->seq = seq;
        fetch_thread(job);
        assert(fetch_busy == 0 && strcmp(chat_chan, "910") == 0);
        assert(chat_state.nmsg == 3);
        assert(strcmp(chat_state.msgs[0].id, "501") == 0 &&
               strcmp(chat_state.msgs[1].id, "502") == 0 &&
               strcmp(chat_state.msgs[2].id, "505") == 0);
        // Case B: channel 910 already loaded with newer live message 506; another REST fetch preserves 506.
        cJSON *ev2 = cJSON_Parse("{\"id\":\"506\",\"channel_id\":\"910\",\"content\":\"live 506\"}");
        assert(ev2);
        on_message("MESSAGE_CREATE", ev2, 0);
        cJSON_Delete(ev2);
        run_fetch("910", "", gen);
        assert(chat_state.nmsg == 4 && strcmp(chat_state.msgs[3].id, "506") == 0);
    }

    // R19-18/19: edits and deletes survive latest, already-loaded, and focused REST snapshots.
    for (int mode = 0; mode < 3; mode++) {
        overlay_account_reset();
        snprintf(fake_token, sizeof fake_token, "tokChanges");
        overlay_note_channel("910");
        if (mode == 1) {
            snprintf(chat_chan, sizeof chat_chan, "910");
            overlay_msg old = {.id = "501", .text = "old"};
            overlay_msg_add(&chat_state, &old);
        } else if (mode == 2)
            open_chat("910 502");
        fake_http_status = 200;
        fake_http_body = "[{\"id\":\"503\",\"channel_id\":\"910\",\"content\":\"stale deleted\"},"
                         "{\"id\":\"502\",\"channel_id\":\"910\",\"content\":\"stale text\"},"
                         "{\"id\":\"501\",\"channel_id\":\"910\",\"content\":\"deleted snapshot\"}]";
        fake_http_hook = inject_snapshot_changes;
        run_fetch("910", mode == 2 ? "502" : "", account_gen);
        assert(chat_state.nmsg == 1 && !strcmp(chat_state.msgs[0].id, "502"));
        assert(!strcmp(chat_state.msgs[0].text, "edited twice"));
        assert(!fetch_changes && !fetch_changes_failed && !fetch_busy);
    }

    pthread_mutex_lock(&chat_mu);
    fetch_change_record("501", NULL);
    fetch_change_record("502", "old account edit");
    pthread_mutex_unlock(&chat_mu);
    overlay_account_reset();
    assert(!fetch_changes && !fetch_changes_failed);

    // 7. R8-16: same-account channel/focus change while fetch is in flight discards stale response.
    {
        overlay_account_reset();
        snprintf(fake_token, sizeof fake_token, "tokS");
        open_chat("910 911");
        const uint64_t gen = account_gen;
        fake_http_status = 200;
        fake_http_body = "[{\"id\":\"601\",\"channel_id\":\"910\",\"content\":\"stale chan 910\"}]";
        fake_http_hook = switch_channel_during_fetch; // switches open_chan to "920", open_focus to "921"
        fetch_busy = 1;
        run_fetch("910", "911", gen);
        assert(fetch_busy == 0);
        assert(chat_state.nmsg == 0 && chat_chan[0] == 0 && loaded_focus[0] == 0);
        // Same-account failed fetch for stale selection must not poison fail_chan either.
        fake_http_status = 500;
        fake_http_body = "";
        fetch_busy = 1;
        run_fetch("910", "911", gen);
        assert(fetch_busy == 0 && fail_chan[0] == 0);
    }

    // 8. R8-6 (partial): overlay_read_command enforces exact size, EOF, magic and NUL-termination.
    {
        char cmd_tmpl[] = "/tmp/overlay-cmd-XXXXXX";
        int fd = mkstemp(cmd_tmpl);
        assert(fd >= 0);
        close(fd);
        overlay_command c = {.signature = OVERLAY_MAGIC, .seq = 42, .text = "mute"};
        FILE *f = fopen(cmd_tmpl, "wb");
        assert(f && fwrite(&c, 1, sizeof c, f) == sizeof c && fclose(f) == 0);
        char out[48] = "";
        assert(overlay_read_command(cmd_tmpl, out, sizeof out) == 42 && strcmp(out, "mute") == 0);
        // Trailing byte fails EOF check.
        f = fopen(cmd_tmpl, "ab");
        assert(f && fputc('X', f) == 'X' && fclose(f) == 0);
        assert(overlay_read_command(cmd_tmpl, out, sizeof out) == 0);
        // Non-NUL-terminated text fails validation.
        memset(c.text, 'A', sizeof c.text);
        f = fopen(cmd_tmpl, "wb");
        assert(f && fwrite(&c, 1, sizeof c, f) == sizeof c && fclose(f) == 0);
        assert(overlay_read_command(cmd_tmpl, out, sizeof out) == 0);
        unlink(cmd_tmpl);
    }

    // 9. R8-9: status.bin freshness handles permitted future timestamps without uint64 underflow.
    {
        assert(overlay_status_fresh(10000, 10000) == 1);
        assert(overlay_status_fresh(10500, 10000) == 1); // +500 ms ahead: permitted
        assert(overlay_status_fresh(11000, 10000) == 1); // +1000 ms boundary: permitted
        assert(overlay_status_fresh(11001, 10000) == 0); // > +1000 ms ahead: rejected
        assert(overlay_status_fresh(7001, 10000) == 1);  // 2999 ms old: fresh
        assert(overlay_status_fresh(7000, 10000) == 0);  // 3000 ms old: stale
        char st_tmpl[] = "/tmp/overlay-status-XXXXXX";
        int fd = mkstemp(st_tmpl);
        assert(fd >= 0);
        close(fd);
        struct { uint64_t signature, token, at_ms, updates; int32_t state; } st = {
            OVERLAY_MAGIC, 1, 20500, 5, 2
        };
        FILE *f = fopen(st_tmpl, "wb");
        assert(f && fwrite(&st, 1, sizeof st, f) == sizeof st && fclose(f) == 0);
        status_last_ok = 0;
        assert(running_at(st_tmpl, 20000) == 1); // +500 ms future timestamp accepted
        st.at_ms = 17000;
        f = fopen(st_tmpl, "wb");
        assert(f && fwrite(&st, 1, sizeof st, f) == sizeof st && fclose(f) == 0);
        assert(running_at(st_tmpl, 20000) == 0); // 3000 ms stale rejected
        unlink(st_tmpl);
    }

    // 10. R8-18: failed thread creation unwinds partial workers and does not register message sink.
    {
        char dir[] = "/tmp/overlay-start-fault-XXXXXX";
        assert(mkdtemp(dir));
        snprintf(shutdown_test_dir, sizeof shutdown_test_dir, "%s", dir);
        assert(write_line_live_to("", "unsafe") == -1);
        assert(write_line_unlocked("", "unsafe") == -1);
        overlay_thread_create = fault_thread_create;
        for (int fail_at_call = 1; fail_at_call <= 4; fail_at_call++) {
            fail_create_on_call = fail_at_call;
            create_attempt = 0;
            fake_msg_sink = NULL;
            fake_sink_sets = 0;
            assert(overlay_start_workers(test_feed_worker, test_avatar_worker, test_mentions_worker) == -1);
            assert(fake_msg_sink == NULL && fake_sink_sets == 0);
            assert(!feed_started && !post_started && !avatar_started && !mentions_started);
            pthread_mutex_lock(&feed_mu);
            const int feed_done = fail_at_call <= 1 || feed_exited;
            const int avatar_done = fail_at_call <= 3 || avatar_exited;
            pthread_mutex_unlock(&feed_mu);
            pthread_mutex_lock(&post_mu);
            const int post_done = fail_at_call <= 2 || post_exited;
            pthread_mutex_unlock(&post_mu);
            assert(feed_done && avatar_done && post_done);
        }
        char text[256];
        snprintf(text, sizeof text, "%s/text.bin", shutdown_test_dir);
        unlink(text);
        assert(rmdir(shutdown_test_dir) == 0);
        shutdown_test_dir[0] = 0;
        overlay_thread_create = pthread_create;
        fail_create_on_call = 0;
    }

    // 11. R8-7 & R8-8: bounded single-worker POST queue and synchronized shutdown drain + IDLE_LINE.
    {
        char dir_tmpl[] = "/tmp/overlay-shut-XXXXXX";
        assert(mkdtemp(dir_tmpl));
        snprintf(shutdown_test_dir, sizeof shutdown_test_dir, "%s", dir_tmpl);
        fake_msg_sink = NULL;
        fake_sink_sets = 0;
        assert(overlay_start_workers(test_feed_worker, test_avatar_worker, test_mentions_worker) == 0);
        assert(fake_msg_sink == on_message && fake_sink_sets == 1);

        // R8-7: block the single post_worker on the 1st message, fill all 16 queue slots, verify 17th drops.
        snprintf(fake_token, sizeof fake_token, "tokQ");
        fake_http_status = 200;
        fake_http_body = "{}";
        post_gate_blocked = 1;
        post_gate_entered = 0;
        fake_http_hook = block_first_post;
        const int posts_before = fake_http_calls;
        assert(outgoing_enqueue(outgoing_new("800", "first")) == 0);
        pthread_mutex_lock(&post_gate_mu);
        struct timespec checkpoint_deadline;
        clock_gettime(CLOCK_REALTIME, &checkpoint_deadline);
        checkpoint_deadline.tv_sec += 2;
        int checkpoint_rc = 0;
        while (!post_gate_entered && checkpoint_rc == 0)
            checkpoint_rc = pthread_cond_timedwait(&post_gate_cv, &post_gate_mu, &checkpoint_deadline);
        const int checkpoint_entered = post_gate_entered;
        if (!checkpoint_entered) {
            post_gate_blocked = 0;
            pthread_cond_broadcast(&post_gate_cv);
        }
        pthread_mutex_unlock(&post_gate_mu);
        if (!checkpoint_entered)
            overlay_stop_workers(shutdown_test_dir);
        assert(checkpoint_entered);
        for (int i = 0; i < OVERLAY_POST_Q_CAP; i++)
            assert(outgoing_enqueue(outgoing_new("800", "queued")) == 0);
        // Queue is full: next message is cleanly dropped (returns -1) instead of spawning a thread.
        assert(outgoing_enqueue(outgoing_new("800", "overflow")) == -1);
        assert(strstr(chat_state.send_error, "queue full"));
        // Account reset drops stale queued items immediately.
        overlay_account_reset();
        assert(!chat_state.send_error[0]);
        pthread_mutex_lock(&post_mu);
        assert(post_count == 0);
        pthread_mutex_unlock(&post_mu);
        // Unblock the single worker so it finishes the 1st POST cleanly.
        pthread_mutex_lock(&post_gate_mu);
        post_gate_blocked = 0;
        pthread_cond_broadcast(&post_gate_cv);
        pthread_mutex_unlock(&post_gate_mu);
        // Enqueue one fresh message and let the worker deliver it.
        snprintf(fake_token, sizeof fake_token, "tokQ2");
        assert(outgoing_enqueue(outgoing_new("800", "fresh")) == 0);
        for (int i = 0; i < 100 && fake_http_calls < posts_before + 2; i++)
            usleep(10000);
        assert(fake_http_calls == posts_before + 2);

        // R8-8: shutdown drains feed/avatar/mentions/post workers and publishes IDLE_LINE without race.
        overlay_stop_workers(shutdown_test_dir);
        assert(!feed_started && !post_started && !avatar_started && !mentions_started);
        assert(write_line_live_to(shutdown_test_dir, "3|c9|o|0||0||||||") == -1);
        char text_path[256];
        assert(snprintf(text_path, sizeof text_path, "%s/text.bin", shutdown_test_dir) < (int)sizeof text_path);
        FILE *f = fopen(text_path, "rb");
        assert(f);
        char content[64] = "";
        const size_t got = fread(content, 1, sizeof content - 1, f);
        fclose(f);
        content[got] = 0;
        assert(strcmp(content, IDLE_LINE) == 0);
        unlink(text_path);
        rmdir(shutdown_test_dir);
    }

    // Shutdown must finish despite a live file write stalled past the 2 s deadline.
    // Keep the registered sink: chat_dispatch reads/calls it without synchronization.
    {
        char dir[] = "/tmp/overlay-write-stall-XXXXXX";
        assert(mkdtemp(dir));
        feed_quitting = 0;
        stall_write = 1; write_entered = allow_write = shutdown_done = 0;
        fake_msg_sink = on_message;
        pthread_t writer, stopper;
        assert(!pthread_create(&writer, NULL, stalled_writer, dir));
        const uint64_t entry_deadline = mono_ms() + 2000;
        while (!write_entered && mono_ms() < entry_deadline)
            usleep(1000);
        const int entered = write_entered;
        if (!entered) {
            allow_write = 1;
            pthread_join(writer, NULL);
            assert(entered);
        }
        const uint64_t began = mono_ms();
        assert(!pthread_create(&stopper, NULL, stop_during_write, dir));
        while (!shutdown_done && mono_ms() - began < 2600)
            usleep(1000);
        const int bounded = shutdown_done;
        // Always unblock and join before asserting, including against the unfixed code.
        allow_write = 1;
        assert(!pthread_join(writer, NULL) && !pthread_join(stopper, NULL));
        const uint64_t idle_deadline = mono_ms() + 2000;
        int pending;
        do {
            pthread_mutex_lock(&feed_mu);
            pending = idle_pending;
            pthread_mutex_unlock(&feed_mu);
            if (pending) usleep(1000);
        } while (pending && mono_ms() < idle_deadline);
        assert(!pending);
        stall_write = 0;
        assert(bounded && feed_quitting);
        assert(fake_msg_sink == on_message);
        assert(write_line_live_to(dir, "late") == -1);
        cJSON *event = cJSON_Parse("{\"id\":\"20\",\"channel_id\":\"600\",\"content\":\"after shutdown\"}");
        assert(event);fake_msg_sink("MESSAGE_CREATE", event, 0);cJSON_Delete(event);
        char text[256];
        assert(snprintf(text, sizeof text, "%s/text.bin", dir) < (int)sizeof text);
        unlink(text);rmdir(dir);
    }

    // R19-20: even the final IDLE write may stall; its copied path outlives shutdown.
    {
        char dir[] = "/tmp/overlay-idle-stall-XXXXXX";
        assert(mkdtemp(dir));
        char text_path[256];
        snprintf(text_path, sizeof text_path, "%s/text.bin", dir);
        feed_quitting = 0;
        stall_write = 1; write_entered = allow_write = shutdown_done = 0;
        pthread_t stopper;
        const uint64_t began = mono_ms();
        assert(!pthread_create(&stopper, NULL, stop_during_write, dir));
        while (!write_entered && mono_ms() - began < 2000)
            usleep(1000);
        const int entered = write_entered;
        while (!shutdown_done && mono_ms() - began < 2600)
            usleep(1000);
        const int bounded = shutdown_done;
        pthread_mutex_lock(&feed_mu);
        const int was_pending = idle_pending;
        pthread_mutex_unlock(&feed_mu);
        const int restart_rejected = was_pending &&
            overlay_start_workers(test_feed_worker, test_avatar_worker, test_mentions_worker) == -1;
        if (bounded)
            memset(dir, 'X', strlen(dir));
        allow_write = 1;
        assert(!pthread_join(stopper, NULL));
        const uint64_t deadline = mono_ms() + 2000;
        int pending;
        do {
            pthread_mutex_lock(&feed_mu);
            pending = idle_pending;
            pthread_mutex_unlock(&feed_mu);
            if (pending) usleep(1000);
        } while (pending && mono_ms() < deadline);
        stall_write = 0;
        assert(entered && bounded && was_pending && restart_rejected && !pending);
        FILE *f = fopen(text_path, "rb");
        char content[64] = "";
        assert(f && fread(content, 1, sizeof content - 1, f) == strlen(IDLE_LINE));
        assert(!fclose(f) && !strcmp(content, IDLE_LINE));
        assert(!unlink(text_path));
        *strrchr(text_path, '/') = 0;
        assert(!rmdir(text_path));
    }

    // 12. R14-11: toggle-off keeps stop_service(); toggle-on after a stop in the same ShellUI
    //     session calls the 5 s reload path once; first enable, startup, and account switch do not.
    {
        const uint64_t gen = account_gen;

        // First enable (was never running/stopped) launches normally and never auto-reloads.
        lc_reset_fakes(0);
        overlay_lifecycle lc = {.started = 1000};
        overlay_lifecycle_step(&lc, 1000, gen, 0, 0, lc_up_state, 0, &lc_ops);
        overlay_lifecycle_step(&lc, 2500, gen, 0, 0, lc_up_state, 0, &lc_ops);
        assert(lc_stop_calls == 0 && lc_launch_calls == 0 && lc_reload_calls == 0 && lc_notify_calls == 0);
        overlay_lifecycle_step(&lc, 5000, gen, 1, 0, lc_up_state, 0, &lc_ops);
        assert(lc_launch_calls == 1 && lc_reload_calls == 0 && lc_notify_calls == 0);
        overlay_lifecycle_step(&lc, 16000, gen, 1, 0, lc_up_state, 0, &lc_ops);
        overlay_lifecycle_step(&lc, 35000, gen, 1, 0, lc_up_state, 0, &lc_ops);
        assert(lc_launch_calls == 1 && lc_reload_calls == 0 && lc_notify_calls == 0);

        // Startup (enabled at boot with autoload=0) launches once and never auto-reloads.
        lc_reset_fakes(0);
        lc = (overlay_lifecycle){.started = 1000};
        overlay_lifecycle_step(&lc, 1000, gen, 1, 0, lc_up_state, 0, &lc_ops);
        overlay_lifecycle_step(&lc, 4200, gen, 1, 0, lc_up_state, 0, &lc_ops);
        overlay_lifecycle_step(&lc, 20000, gen, 1, 0, lc_up_state, 0, &lc_ops);
        overlay_lifecycle_step(&lc, 35000, gen, 1, 0, lc_up_state, 0, &lc_ops);
        assert(lc_launch_calls == 1 && lc_reload_calls == 0 && lc_notify_calls == 0);

        // Off-then-on after a stop in the same session calls stop_service(), notifies, and reloads once.
        lc_reset_fakes(1);
        lc = (overlay_lifecycle){.started = 1000, .launched = 1};
        overlay_lifecycle_step(&lc, 10000, gen, 1, 0, lc_up_state, 0, &lc_ops);
        overlay_lifecycle_step(&lc, 11000, gen, 0, 0, lc_up_state, 0, &lc_ops);
        overlay_lifecycle_step(&lc, 11800, gen, 0, 0, lc_up_state, 0, &lc_ops);
        assert(lc_stop_calls == 0);
        overlay_lifecycle_step(&lc, 12200, gen, 0, 0, lc_up_state, 0, &lc_ops);
        assert(lc_stop_calls == 1 && lc_reload_calls == 0 && lc_notify_calls == 0);
        lc_up_state = 0;
        overlay_lifecycle_step(&lc, 12400, gen, 0, 0, lc_up_state, 0, &lc_ops);
        overlay_lifecycle_step(&lc, 13000, gen, 1, 0, lc_up_state, 0, &lc_ops);
        assert(lc_notify_calls == 1 && lc_reload_calls == 0 && lc_launch_calls == 0);
        overlay_lifecycle_step(&lc, 17800, gen, 1, 0, lc_up_state, 0, &lc_ops);
        assert(lc_notify_calls == 1 && lc_reload_calls == 0 && lc_launch_calls == 0);
        overlay_lifecycle_step(&lc, 18000, gen, 1, 0, lc_up_state, 0, &lc_ops);
        assert(lc_notify_calls == 1 && lc_reload_calls == 1 && lc_launch_calls == 0);
        // Does not re-trigger reload or launch on subsequent ticks if worker stays down.
        overlay_lifecycle_step(&lc, 25000, gen, 1, 0, lc_up_state, 0, &lc_ops);
        overlay_lifecycle_step(&lc, 45000, gen, 1, 0, lc_up_state, 0, &lc_ops);
        assert(lc_notify_calls == 1 && lc_reload_calls == 1 && lc_launch_calls == 0);

        // Toggling off during the 5 s countdown cancels it; re-enabling still reloads once.
        lc_reset_fakes(1);
        lc = (overlay_lifecycle){.started = 1000, .launched = 1};
        overlay_lifecycle_step(&lc, 2000, gen, 0, 0, lc_up_state, 0, &lc_ops);
        overlay_lifecycle_step(&lc, 3200, gen, 0, 0, lc_up_state, 0, &lc_ops);
        assert(lc_stop_calls == 1);
        lc_up_state = 0;
        overlay_lifecycle_step(&lc, 3400, gen, 0, 0, lc_up_state, 0, &lc_ops);
        overlay_lifecycle_step(&lc, 4000, gen, 1, 0, lc_up_state, 0, &lc_ops);
        assert(lc_notify_calls == 1 && lc_reload_calls == 0);
        overlay_lifecycle_step(&lc, 6000, gen, 0, 0, lc_up_state, 0, &lc_ops);
        overlay_lifecycle_step(&lc, 10000, gen, 0, 0, lc_up_state, 0, &lc_ops);
        assert(lc_reload_calls == 0);
        overlay_lifecycle_step(&lc, 11000, gen, 1, 0, lc_up_state, 0, &lc_ops);
        overlay_lifecycle_step(&lc, 16000, gen, 1, 0, lc_up_state, 0, &lc_ops);
        assert(lc_notify_calls == 2 && lc_reload_calls == 1);

        // Account switch after a stop (or during an armed countdown) does not auto-reload.
        lc_reset_fakes(1);
        lc = (overlay_lifecycle){.started = 1000, .launched = 1};
        const uint64_t gen_user_a = account_gen;
        overlay_lifecycle_step(&lc, 2000, gen_user_a, 0, 0, lc_up_state, 0, &lc_ops);
        overlay_lifecycle_step(&lc, 3200, gen_user_a, 0, 0, lc_up_state, 0, &lc_ops);
        assert(lc_stop_calls == 1);
        lc_up_state = 0;
        overlay_lifecycle_step(&lc, 3400, gen_user_a, 0, 0, lc_up_state, 0, &lc_ops);
        overlay_account_reset();
        const uint64_t gen_user_b = account_gen;
        assert(gen_user_b != gen_user_a);
        overlay_lifecycle_step(&lc, 4000, gen_user_b, 1, 0, lc_up_state, 0, &lc_ops);
        overlay_lifecycle_step(&lc, 10000, gen_user_b, 1, 0, lc_up_state, 0, &lc_ops);
        overlay_lifecycle_step(&lc, 25000, gen_user_b, 1, 0, lc_up_state, 0, &lc_ops);
        assert(lc_reload_calls == 0 && lc_notify_calls == 0);

        lc_reset_fakes(1);
        lc = (overlay_lifecycle){.started = 1000, .launched = 1};
        const uint64_t gen_c1 = account_gen;
        overlay_lifecycle_step(&lc, 2000, gen_c1, 0, 0, lc_up_state, 0, &lc_ops);
        overlay_lifecycle_step(&lc, 3200, gen_c1, 0, 0, lc_up_state, 0, &lc_ops);
        lc_up_state = 0;
        overlay_lifecycle_step(&lc, 3400, gen_c1, 0, 0, lc_up_state, 0, &lc_ops);
        overlay_lifecycle_step(&lc, 4000, gen_c1, 1, 0, lc_up_state, 0, &lc_ops);
        assert(lc_notify_calls == 1 && lc_reload_calls == 0);
        overlay_account_reset();
        const uint64_t gen_c2 = account_gen;
        overlay_lifecycle_step(&lc, 6000, gen_c2, 1, 0, lc_up_state, 0, &lc_ops);
        overlay_lifecycle_step(&lc, 10000, gen_c2, 1, 0, lc_up_state, 0, &lc_ops);
        assert(lc_reload_calls == 0);
        assert(lc_launch_calls == 1 && lc.launched && !lc.reload_at && !lc.reload_toggle_gen);
    }

    // R17-7/R19-21: reload admission never counts as startup; failure restores paced eligibility.
    {
        const uint64_t gen = account_gen;
        lc_reset_fakes(0);
        overlay_lifecycle lc = {.started = 1000};
        overlay_lifecycle_step(&lc, 1000, gen, 1, 0, 0, 1, &lc_ops);
        overlay_lifecycle_step(&lc, 7000, gen, 1, 0, 0, 1, &lc_ops);
        assert(!lc.launched && !lc_launch_calls);
        lc_reload_outcome = -1;
        overlay_lifecycle_step(&lc, 8000, gen, 1, 0, 0, 0, &lc_ops);
        overlay_lifecycle_step(&lc, 17999, gen, 1, 0, 0, 0, &lc_ops);
        assert(!lc_launch_calls && !lc.launched && !lc.auto_reloaded);
        overlay_lifecycle_step(&lc, 18000, gen, 1, 0, 0, 0, &lc_ops);
        assert(lc_launch_calls == 1 && lc.launched);

        // Both failed admission and asynchronous failure retry the toggle reload after pacing.
        for (int async = 0; async < 2; async++) {
            lc_reset_fakes(0);
            lc = (overlay_lifecycle){.started = 1000, .stopped_gen = gen};
            overlay_lifecycle_step(&lc, 2000, gen, 1, 0, 0, 0, &lc_ops);
            lc_reload_return = async ? 0 : -1;
            overlay_lifecycle_step(&lc, 7000, gen, 1, 0, 0, 0, &lc_ops);
            if (async) {
                overlay_lifecycle_step(&lc, 8000, gen, 1, 0, 0, 1, &lc_ops);
                lc_reload_outcome = -1;
                overlay_lifecycle_step(&lc, 9000, gen, 1, 0, 0, 0, &lc_ops);
            } else {
                // Thread-create failure is returned immediately and reported again as an outcome.
                lc_reload_outcome = -1;
                overlay_lifecycle_step(&lc, 8000, gen, 1, 0, 0, 0, &lc_ops);
            }
            const uint64_t retry = lc.launch_retry_at;
            assert(!lc.launched && !lc.auto_reloaded && lc.stopped_gen == gen);
            overlay_lifecycle_step(&lc, retry - 1, gen, 1, 0, 0, 0, &lc_ops);
            assert(lc_notify_calls == 1 && lc_reload_calls == 1 && !lc_launch_calls);
            lc_reload_return = 0;
            overlay_lifecycle_step(&lc, retry, gen, 1, 0, 0, 0, &lc_ops);
            overlay_lifecycle_step(&lc, retry + 5000, gen, 1, 0, 0, 0, &lc_ops);
            assert(lc_notify_calls == 2 && lc_reload_calls == 2 && !lc_launch_calls);
            lc_reload_outcome = 1;
            overlay_lifecycle_step(&lc, retry + 6000, gen, 1, 0, 1, 0, &lc_ops);
            assert(lc.launched && !lc.reload_toggle_gen);
        }
    }

    // R8-13: avatar components cannot escape cache paths or alter CDN URL structure.
    {
        chat_person who = {.id = "123456789", .avatar = "a_0123abcd"};
        char stem[64];
        assert(avatar_key(&who, stem, sizeof stem) && !strcmp(stem, "123456789_a_0123abcd"));
        who.avatar[0] = 0;
        assert(avatar_key(&who, stem, sizeof stem) && !strncmp(stem, "123456789_e", 11));
        static const char *const bad[] = {"../escape", "a/b", "a\\b", "a?b", "a#b", "a%b", "a.b", "a|b"};
        for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
            snprintf(who.avatar, sizeof who.avatar, "%s", bad[i]);
            assert(!avatar_key(&who, stem, sizeof stem) && !stem[0]);
        }
        who.avatar[0] = 0;
        snprintf(who.id, sizeof who.id, "../123");
        assert(!avatar_key(&who, stem, sizeof stem) && !stem[0]);
        who.id[0] = 0;
        assert(!avatar_key(&who, stem, sizeof stem));
        memset(who.id, '1', sizeof who.id);
        assert(!avatar_key(&who, stem, sizeof stem));
        snprintf(who.id, sizeof who.id, "123");
        memset(who.avatar, 'a', sizeof who.avatar);
        assert(!avatar_key(&who, stem, sizeof stem));
        who.avatar[0] = 0;
        assert(!avatar_key(&who, stem, 2) && !stem[0]);
    }

    // R8-13: only a complete, closed token replaces the old stop file.
    {
        char dir[] = "/tmp/overlay-stop-token-XXXXXX";
        assert(mkdtemp(dir));
        char request_path[320], stop_path[320], tmp[320];
        snprintf(request_path, sizeof request_path, "%s/request.bin", dir);
        snprintf(stop_path, sizeof stop_path, "%s/stop.bin", dir);
        snprintf(tmp, sizeof tmp, "%s/stop.bin.tmp", dir);
        unsigned char request[24] = {0};
        memcpy(request + 16, "NEWTOKEN", 8);
        FILE *f = fopen(request_path, "wb");
        assert(f && fwrite(request, 1, sizeof request, f) == sizeof request && !fclose(f));
        f = fopen(stop_path, "wb");
        assert(f && fwrite("OLDTOKEN", 1, 8, f) == 8 && !fclose(f));
        snprintf(token_visible_path, sizeof token_visible_path, "%s", stop_path);
        for (int fault = 0; fault < 3; fault++) {
            token_write_fault = fault == 0;
            token_close_fault = fault == 1;
            token_rename_fault = fault == 2;
            assert(stop_service_at(dir) == -1);
            assert(access(tmp, F_OK) == -1);
        }
        token_write_fault = token_close_fault = token_rename_fault = 0;
        assert(stop_service_at(dir) == 0);
        token_visible_path[0] = 0;
        unsigned char token[9] = {0};
        f = fopen(stop_path, "rb");
        assert(f && fread(token, 1, sizeof token, f) == 8 && !memcmp(token, "NEWTOKEN", 8));
        assert(!fclose(f));
        f = fopen(request_path, "wb");
        assert(f && fwrite(request, 1, sizeof request - 1, f) == sizeof request - 1 && !fclose(f));
        assert(stop_service_at(dir) == -1);
        assert(!unlink(request_path) && !unlink(stop_path) && !rmdir(dir));
    }

    // R12-3: FIFOs at overlay runtime file paths must fail immediately without blocking.
    {
        char fdir[] = "/tmp/overlay-fifo-XXXXXX";
        assert(mkdtemp(fdir));
        char fifo[256];
        snprintf(fifo, sizeof fifo, "%s/runtime.bin", fdir);
        assert(mkfifo(fifo, 0600) == 0);
        char cmd_text[64], out_text[64], out_chan[32];
        alarm(2);
        assert(overlay_read_command(fifo, cmd_text, sizeof cmd_text) == 0);
        assert(overlay_read_outbox(fifo, out_text, sizeof out_text, out_chan, sizeof out_chan) == 0);
        pthread_mutex_lock(&status_mu);
        status_last_ok = 0;
        pthread_mutex_unlock(&status_mu);
        assert(running_at(fifo, 5000) == 0);
        alarm(0);
        assert(unlink(fifo) == 0 && rmdir(fdir) == 0);
    }

    {
        char parent[] = "/tmp/overlay-legacy-parent-XXXXXX";
        char worker[] = "/tmp/overlay-legacy-worker-XXXXXX";
        int p = mkstemp(parent), w = mkstemp(worker);
        assert(p >= 0 && w >= 0);
        assert(!legacy_running_at(parent, worker));
        assert(!flock(p, LOCK_EX | LOCK_NB));
        assert(legacy_running_at(parent, worker));
        close(p);
        assert(!flock(w, LOCK_EX | LOCK_NB));
        assert(legacy_running_at(parent, worker));
        close(w);
        assert(!legacy_running_at(parent, worker));
        unlink(parent); unlink(worker);
        assert(!legacy_running_at(parent, worker));
    }
    puts("overlay account reset, fetch merge/selection, cmd EOF, status freshness, bounded post queue and worker lifecycle passed");
    return 0;
}
