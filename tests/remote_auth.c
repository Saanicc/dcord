// SPDX-License-Identifier: AGPL-3.0-or-later
// Real attempt loop and key setup; every network boundary is a host stub.
#include "../src/remote_auth.c"

#include <assert.h>
#include <errno.h>
#include <sys/random.h>

static int opens, receives, closes, cancel_on_open, switch_user, browser;

int tls_random(void *unused, unsigned char *out, size_t len)
{
    (void)unused;
    while (len) {
        ssize_t n = getrandom(out, len, 0);
        if (n < 0 && errno == EINTR) continue;
        assert(n > 0);
        out += n;
        len -= (size_t)n;
    }
    return 0;
}
void tls_close(tls_conn *tls) { (void)tls; }
int ws_open(ws_conn *ws, const char *url)
{
    (void)ws;
    assert(strcmp(url, REMOTE_AUTH_URL) == 0);
    ++opens;
    if (opens == 1 && cancel_on_open) remote_auth_restart();
    return 0;
}
int ws_recv(ws_conn *ws, int timeout_ms)
{
    assert(timeout_ms <= 1000);
    ++receives;
    if (opens == 1) {
        remote_auth_restart();
        // A queued ticket from the cancelled attempt must never be redeemed.
        ws->msg = (unsigned char *)"{\"op\":\"pending_login\",\"ticket\":\"stale\"}";
        return WS_TEXT;
    }
    return WS_CLOSE;
}
int ws_send(ws_conn *ws, int op, const void *data, size_t len)
{
    (void)ws; (void)op; (void)data; (void)len;
    return 0;
}
void ws_close(ws_conn *ws, uint16_t code)
{
    (void)ws;
    assert(code == 1000);
    ++closes;
}
int browser_auth_pending(void) { return browser; }
int gateway_switching(void) { return switch_user; }
void status_qr(const char *qr) { assert(!qr); }
void status_state(const char *state) { assert(strcmp(state, "login") == 0); }
void status_note(const char *note) { assert(!note); }
void log_printf(const char *fmt, ...) { (void)fmt; }
http_response http_request(const char *method, const char *path, const char *body, const char *token)
{
    (void)method; (void)path; (void)body; (void)token;
    assert(0 && "cancelled ticket must not reach HTTP");
    return (http_response){.status = -1};
}

int main(void)
{
    for (cancel_on_open = 0; cancel_on_open <= 1; ++cancel_on_open) {
        opens = receives = closes = 0;
        char token[256] = "";
        assert(remote_auth_login(token, sizeof token) == -1);
        assert(opens == 2 && closes == 2 && !token[0]);
        assert(receives == (cancel_on_open ? 1 : 2));
    }
    cancel_on_open = 0;
    browser = 1;
    opens = receives = closes = 0;
    char token[256] = "";
    assert(remote_auth_login(token, sizeof token) == -1);
    assert(opens == 1 && receives == 0 && closes == 1);
    browser = 0;
    switch_user = 1;
    opens = receives = closes = 0;
    assert(remote_auth_login(token, sizeof token) == -1);
    assert(opens == 1 && receives == 0 && closes == 1);
    puts("remote auth: cancellation generation, stale ticket, browser/user handoff passed");
    return 0;
}
