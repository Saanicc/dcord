// SPDX-License-Identifier: AGPL-3.0-or-later
// Host regressions for R1-10 (ws_recv_wake mid-frame + TLS BIO wake),
// R12-7 (HTTP/TLS overall monotonic transaction deadline), and
// R14-12 (cancellable ws_open_cancel / tls_connect_cancel).
#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "../src/tls.c"
#include "../src/ws.c"

void log_printf(const char *fmt, ...)
{
    (void)fmt;
}

char *props_header(void)
{
    return strdup("");
}

// Include http.c under a small mockable TLS wrapper to verify overall deadline enforcement
// across trickling reads in both exchange() and http_get_url().
static int fake_tls_active;
static int64_t fake_clock_ms;
static const char *fake_reply;
static size_t fake_reply_len, fake_reply_pos;
static int64_t fake_step_ms;
static int fake_tls_reads;

static int64_t http_test_now_ms(void)
{
    return fake_tls_active ? fake_clock_ms : tls_now_ms();
}

static int http_test_connect_deadline(tls_conn *c, const char *host, const char *port, int64_t deadline_ms)
{
    (void)host;
    (void)port;
    memset(c, 0, sizeof *c);
    c->wake_fd = -1;
    c->deadline_ms = deadline_ms;
    return 0;
}

static int http_test_write_all(tls_conn *c, const void *buf, size_t len)
{
    (void)c;
    (void)buf;
    (void)len;
    return 0;
}

static int http_test_read(tls_conn *c, void *buf, size_t len)
{
    fake_tls_reads++;
    fake_clock_ms += fake_step_ms;
    if (c->deadline_ms > 0 && fake_clock_ms >= c->deadline_ms) {
        c->timed_out = 1;
        return MBEDTLS_ERR_SSL_TIMEOUT;
    }
    if (fake_reply_pos >= fake_reply_len)
        return 0;
    size_t take = len > 1 ? 1 : len; // trickle 1 byte per read
    if (take > fake_reply_len - fake_reply_pos)
        take = fake_reply_len - fake_reply_pos;
    memcpy(buf, fake_reply + fake_reply_pos, take);
    fake_reply_pos += take;
    return (int)take;
}

static void http_test_close(tls_conn *c)
{
    (void)c;
}

#define tls_now_ms http_test_now_ms
#define tls_connect_deadline http_test_connect_deadline
#define tls_write_all http_test_write_all
#define tls_read http_test_read
#define tls_close http_test_close
#include "../src/http.c"
#undef tls_now_ms
#undef tls_connect_deadline
#undef tls_write_all
#undef tls_read
#undef tls_close

static int allow_all(const char *host)
{
    (void)host;
    return 1;
}

static int sink_count(void *user, const void *data, size_t len)
{
    (void)data;
    *(size_t *)user += len;
    return 1;
}

// R1-10: ws_recv_wake must interrupt cleanly on wake_fd even mid-frame and mid-fragment,
// then resume and deliver the complete message when the remaining bytes arrive.
static void test_r1_10_ws_partial_frame_wake(void)
{
    int net[2], wake[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, net) == 0);
    assert(pipe(wake) == 0);
    ws_conn ws;
    memset(&ws, 0, sizeof ws);
    ws.tls.wake_fd = -1;
    mbedtls_ssl_init(&ws.tls.ssl);
    ws.tls.net.fd = net[0];

    // Feed only 6 bytes of a 12-byte text frame: [0x81, 0x0a, "hell"] (missing "o world").
    const unsigned char part1[] = {0x81, 0x0a, 'h', 'e', 'l', 'l'};
    memcpy(ws.rbuf, part1, sizeof part1);
    ws.rpos = 0;
    ws.rlen = sizeof part1;

    // Make wake_fd readable: ws_recv_wake must return 0 promptly instead of blocking in TLS.
    assert(write(wake[1], "w", 1) == 1);
    int64_t began = tls_now_ms();
    assert(ws_recv_wake(&ws, 2000, wake[0]) == 0);
    assert(tls_now_ms() - began < 500);
    assert(ws.rx_stage == 4 && ws.rx_have == 4 && ws.rx_need == 10);

    // Drain wake_fd and supply the remaining 6 bytes of the frame.
    char drain;
    assert(read(wake[0], &drain, 1) == 1);
    const unsigned char part2[] = {'o', ' ', 'w', 'o', 'r', 'l', 'd'};
    memcpy(ws.rbuf, part2, 6);
    ws.rpos = 0;
    ws.rlen = 6;
    assert(ws_recv_wake(&ws, 2000, wake[0]) == WS_TEXT);
    assert(ws.msg_len == 10 && strcmp((const char *)ws.msg, "hello worl") == 0);

    // Fragmented message with a wake between fragments: [FIN=0, "foo"] -> wake -> [FIN=1, "bar"].
    const unsigned char frag1[] = {0x01, 0x03, 'f', 'o', 'o'};
    memcpy(ws.rbuf, frag1, sizeof frag1);
    ws.rpos = 0;
    ws.rlen = sizeof frag1;
    assert(write(wake[1], "w", 1) == 1);
    began = tls_now_ms();
    assert(ws_recv_wake(&ws, 2000, wake[0]) == 0);
    assert(tls_now_ms() - began < 500);
    assert(read(wake[0], &drain, 1) == 1);
    const unsigned char frag2[] = {0x80, 0x03, 'b', 'a', 'r'};
    memcpy(ws.rbuf, frag2, sizeof frag2);
    ws.rpos = 0;
    ws.rlen = sizeof frag2;
    assert(ws_recv_wake(&ws, 2000, wake[0]) == WS_TEXT);
    assert(ws.msg_len == 6 && strcmp((const char *)ws.msg, "foobar") == 0);

    // Direct tls_bio_recv wake test: stalled peer socket must return WANT_READ immediately on wake_fd.
    tls_conn tc;
    memset(&tc, 0, sizeof tc);
    tc.net.fd = net[0];
    tc.wake_fd = wake[0];
    tc.read_deadline_ms = tls_now_ms() + 2000;
    assert(write(wake[1], "w", 1) == 1);
    unsigned char tmp[16];
    began = tls_now_ms();
    assert(tls_bio_recv(&tc, tmp, sizeof tmp) == MBEDTLS_ERR_SSL_WANT_READ);
    assert(tc.woke == 1 && tls_now_ms() - began < 500);

    // Direct tls_bio_recv overall deadline test (R12-7): expires in ~120 ms, not 15 s.
    assert(read(wake[0], &drain, 1) == 1);
    memset(&tc, 0, sizeof tc);
    tc.net.fd = net[0];
    tc.wake_fd = -1;
    tc.deadline_ms = tls_now_ms() + 120;
    began = tls_now_ms();
    assert(tls_bio_recv(&tc, tmp, sizeof tmp) == MBEDTLS_ERR_SSL_TIMEOUT);
    int64_t dt = tls_now_ms() - began;
    assert(tc.timed_out == 1 && dt >= 100 && dt < 1000);

    free(ws.msg);
    mbedtls_ssl_free(&ws.tls.ssl);
    close(net[0]);
    close(net[1]);
    close(wake[0]);
    close(wake[1]);
}

// R12-7: slow trickling HTTP replies must abort when the overall transaction deadline passes
// rather than returning a truncated 200 OK or running indefinitely.
static void test_r12_7_http_overall_deadline(void)
{
    int saved_ex = http_exchange_timeout_ms;
    int saved_dl = http_download_small_timeout_ms;
    http_exchange_timeout_ms = 500;
    http_download_small_timeout_ms = 500;
    fake_tls_active = 1;

    // 1. exchange() / http_get: headers + partial body trickled past 500 ms -> status -1.
    fake_clock_ms = 1000;
    fake_step_ms = 40;
    fake_reply = "HTTP/1.0 200 OK\r\n\r\n0123456789abcdefghij";
    fake_reply_len = strlen(fake_reply);
    fake_reply_pos = 0;
    fake_tls_reads = 0;
    http_response r = http_get("example.com", "/slow");
    assert(r.status == -1 && r.body == NULL && fake_tls_reads < (int)fake_reply_len);

    // 2. http_get_url(): headers + partial body trickled past 500 ms -> -1 (never 200!).
    fake_clock_ms = 1000;
    fake_step_ms = 40;
    fake_reply_pos = 0;
    fake_tls_reads = 0;
    size_t sink_bytes = 0;
    int status = http_get_url("https://example.com/file", allow_all, 1024, sink_count, &sink_bytes);
    assert(status == -1 && fake_tls_reads < (int)fake_reply_len);

    // 3. Fast reply well within deadline succeeds cleanly.
    fake_clock_ms = 1000;
    fake_step_ms = 1;
    fake_reply_pos = 0;
    r = http_get("example.com", "/fast");
    assert(r.status == 200 && r.body && strcmp(r.body, "0123456789abcdefghij") == 0);
    free(r.body);

    fake_clock_ms = 1000;
    fake_step_ms = 1;
    fake_reply_pos = 0;
    sink_bytes = 0;
    status = http_get_url("https://example.com/file", allow_all, 1024, sink_count, &sink_bytes);
    assert(status == 200 && sink_bytes == 20);

    int saved_large = http_download_large_timeout_ms;
    int saved_idle = http_download_idle_timeout_ms;
    // Twenty seconds per byte takes longer than the old ten-minute deadline.
    fake_clock_ms = 1000;fake_step_ms = 20000;fake_reply_pos = 0;sink_bytes = 0;
    status = http_get_url("https://example.com/file", allow_all, 3u << 20, sink_count, &sink_bytes);
    assert(status == 200 && sink_bytes == 20 && fake_clock_ms > 601000);
    http_download_idle_timeout_ms = 500;
    fake_clock_ms = 1000;fake_step_ms = 600;fake_reply_pos = 0;
    assert(http_get_url("https://example.com/file", allow_all, 3u << 20, sink_count, &sink_bytes) == -1);
    http_download_large_timeout_ms = 1500;
    fake_clock_ms = 1000;fake_step_ms = 100;fake_reply_pos = 0;
    assert(http_get_url("https://example.com/file", allow_all, 3u << 20, sink_count, &sink_bytes) == -1);
    http_download_large_timeout_ms = saved_large;
    http_download_idle_timeout_ms = saved_idle;
    fake_tls_active = 0;
    http_exchange_timeout_ms = saved_ex;
    http_download_small_timeout_ms = saved_dl;
}

static atomic_int cancel_flag;
static int check_cancel(void *ctx)
{
    (void)ctx;
    return atomic_load(&cancel_flag) != 0;
}

static void *cancel_soon(void *arg)
{
    (void)arg;
    usleep(60000);
    atomic_store(&cancel_flag, 1);
    return NULL;
}

// R14-12: ws_open_cancel must abort a stalled TLS handshake promptly when cancel fires.
static void test_r14_12_ws_open_cancel(void)
{
    assert(tls_global_init() == 0);
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    assert(srv >= 0);
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    assert(bind(srv, (struct sockaddr *)&addr, sizeof addr) == 0);
    socklen_t alen = sizeof addr;
    assert(getsockname(srv, (struct sockaddr *)&addr, &alen) == 0);
    assert(listen(srv, 4) == 0);
    unsigned port = ntohs(addr.sin_port);

    char url[64];
    snprintf(url, sizeof url, "wss://127.0.0.1:%u/?v=8", port);
    atomic_store(&cancel_flag, 0);
    pthread_t th;
    assert(pthread_create(&th, NULL, cancel_soon, NULL) == 0);
    ws_conn ws;
    int64_t began = tls_now_ms();
    int rc = ws_open_cancel(&ws, url, check_cancel, NULL);
    int64_t elapsed = tls_now_ms() - began;
    tls_close(&ws.tls);
    assert(pthread_join(th, NULL) == 0);
    close(srv);
    assert(rc == -1 && elapsed < 1500);
}

int main(void)
{
    test_r1_10_ws_partial_frame_wake();
    test_r12_7_http_overall_deadline();
    test_r14_12_ws_open_cancel();
    puts("ws/http: partial-frame wake, overall TLS/HTTP deadlines, and ws_open_cancel passed");
    return 0;
}
