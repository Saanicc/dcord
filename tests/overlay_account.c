// SPDX-License-Identifier: AGPL-3.0-or-later
// Host regression tests for overlay account-switch isolation (R8-2):
// overlay_account_reset() clears chat/mentions state, invalidates in-flight fetch jobs
// via account generation, and makes the inbox mentions fetch restartable for the next user.
#define OVERLAY_ACCOUNT_TEST
#include "../src/overlay.c"

#include <assert.h>
#include <stdarg.h>

static char fake_me[24];
static char fake_token[256];
static int fake_http_status = 200;
static const char *fake_http_body = "[]";
static int fake_http_calls = 0;
static char fake_http_last_token[256];
static int fake_reset_during_http = 0;
static int fake_long_place = 0;

void log_printf(const char *fmt, ...)
{
    (void)fmt;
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
    (void)path;
    (void)json;
    fake_http_calls++;
    snprintf(fake_http_last_token, sizeof fake_http_last_token, "%s", token ? token : "");
    if (fake_reset_during_http) {
        fake_reset_during_http = 0;
        overlay_account_reset();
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
    fetch_job *job = malloc(sizeof *job);
    assert(job);
    snprintf(job->chan, sizeof job->chan, "%s", chan);
    snprintf(job->around, sizeof job->around, "%s", around);
    job->gen = gen;
    fetch_thread(job);
}

int main(void)
{
    // 1. User A signs in, opens a channel, receives a live mention, fetches messages & inbox mentions.
    snprintf(fake_me, sizeof fake_me, "1001");
    snprintf(fake_token, sizeof fake_token, "tokA");
    overlay_note_channel("500");
    open_chat("600 601");
    assert(strcmp(app_chan, "500") == 0);
    assert(strcmp(open_chan, "600") == 0 && strcmp(open_focus, "601") == 0);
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
    overlay_account_reset();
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

    puts("overlay account reset: state clear, generation-gated fetches and restartable mentions passed");
    return 0;
}
