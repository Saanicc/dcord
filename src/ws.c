#include "ws.h"

#include <stdio.h>
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>

#include "log.h"

size_t ws_frame(unsigned char *out, int opcode, const void *data, size_t len, uint32_t mask)
{
    size_t n = 0;
    out[n++] = 0x80 | (unsigned char)opcode; // FIN, never fragment outgoing frames
    if (len < 126) {
        out[n++] = 0x80 | (unsigned char)len;
    } else if (len < 65536) {
        out[n++] = 0x80 | 126;
        out[n++] = (unsigned char)(len >> 8);
        out[n++] = (unsigned char)len;
    } else {
        out[n++] = 0x80 | 127;
        for (int i = 7; i >= 0; i--)
            out[n++] = (unsigned char)((uint64_t)len >> (8 * i));
    }
    unsigned char m[4] = {mask >> 24, mask >> 16, mask >> 8, mask};
    memcpy(out + n, m, 4);
    n += 4;
    const unsigned char *p = data;
    for (size_t i = 0; i < len; i++)
        out[n + i] = p[i] ^ m[i & 3];
    return n + len;
}

int ws_send(ws_conn *ws, int opcode, const void *data, size_t len)
{
    unsigned char stack[1024], *buf = len + 14 <= sizeof stack ? stack : malloc(len + 14);
    if (!buf)
        return -1;
    // ponytail: rand() mask; masking only guards browser proxies, not us. Seeded in main.
    size_t n = ws_frame(buf, opcode, data, len, (uint32_t)rand());
    int ret = tls_write_all(&ws->tls, buf, n);
    if (buf != stack)
        free(buf);
    return ret;
}

static int read_exact(ws_conn *ws, void *dst, size_t len)
{
    unsigned char *d = dst;
    while (len > 0) {
        if (ws->rpos == ws->rlen) {
            int r = tls_read(&ws->tls, ws->rbuf, sizeof ws->rbuf);
            if (r <= 0)
                return -1;
            ws->rpos = 0;
            ws->rlen = (size_t)r;
        }
        size_t take = ws->rlen - ws->rpos < len ? ws->rlen - ws->rpos : len;
        memcpy(d, ws->rbuf + ws->rpos, take);
        ws->rpos += take;
        d += take;
        len -= take;
    }
    return 0;
}

// Discord sends READY compressed, a few MB at most.
#define WS_MAX_MESSAGE ((size_t)16 << 20)

static int msg_reserve(ws_conn *ws, size_t need)
{
    if (need <= ws->msg_cap)
        return 0;
    size_t cap = ws->msg_cap ? ws->msg_cap : 65536;
    while (cap < need)
        cap *= 2;
    unsigned char *p = realloc(ws->msg, cap);
    if (!p)
        return -1;
    ws->msg = p;
    ws->msg_cap = cap;
    return 0;
}

int ws_open_cancel(ws_conn *ws, const char *url, tls_cancel_fn cancel, void *ctx)
{
    char host[256], path[512];
    memset(ws, 0, sizeof *ws);
    ws->tls.wake_fd = -1;
    mbedtls_net_init(&ws->tls.net); // fd -1, so tls_close after an early failure is harmless
    mbedtls_ssl_init(&ws->tls.ssl);
    if (cancel && cancel(ctx))
        return -1;
    const char *rest = strncmp(url, "wss://", 6) == 0 ? url + 6 : url;
    size_t hlen = strcspn(rest, "/?");
    if (hlen == 0 || hlen >= sizeof host)
        return -1;
    memcpy(host, rest, hlen);
    host[hlen] = 0;
    snprintf(path, sizeof path, "%s%s", rest[hlen] == '/' ? "" : "/", rest + hlen);

    // host may carry ":port" (voice endpoints do); the default is 443.
    char name[256], port[8] = "443";
    snprintf(name, sizeof name, "%s", host);
    char *colon = strrchr(name, ':');
    if (colon) {
        *colon = 0;
        snprintf(port, sizeof port, "%s", colon + 1);
    }
    int64_t deadline = tls_now_ms() + 15000;
    if (tls_connect_cancel(&ws->tls, name, port, deadline, cancel, ctx) != 0)
        return -1;

    char req[1024];
    // ponytail: fixed Sec-WebSocket-Key; we do not verify Sec-WebSocket-Accept either.
    int n = snprintf(req, sizeof req,
                     "GET %s HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                     "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n"
                     "Origin: https://discord.com\r\n"
                     "User-Agent: Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) "
                     "Chrome/152.0.0.0 Safari/537.36\r\n\r\n",
                     path, host);
    if (tls_write_all(&ws->tls, req, (size_t)n) != 0)
        return -1;

    // Read the response headers byte by byte so frame bytes after them stay in rbuf.
    char resp[2048];
    size_t len = 0;
    while (len < sizeof resp - 1) {
        if (read_exact(ws, resp + len, 1) != 0)
            return -1;
        len++;
        if (len >= 4 && memcmp(resp + len - 4, "\r\n\r\n", 4) == 0)
            break;
    }
    resp[len] = 0;
    if (strncmp(resp, "HTTP/1.1 101", 12) != 0) {
        int status = -1;
        sscanf(resp, "HTTP/%*s %d", &status);
        LOG("ws: upgrade refused: HTTP %d (%zu header bytes)", status, len);
        return -1;
    }
    tls_set_deadline(&ws->tls, 0); // handshake done; normal per-frame timeouts apply
    return 0;
}

int ws_open(ws_conn *ws, const char *url)
{
    return ws_open_cancel(ws, url, NULL, NULL);
}

int ws_recv(ws_conn *ws, int timeout_ms)
{
    return ws_recv_wake(ws, timeout_ms, -1);
}

// Fill dst[*have..need) without blocking past end or ignoring wake_fd.
// Returns 1 when complete, 0 when interrupted by wake_fd/timeout, -1 on EOF/error.
static int pull_bytes(ws_conn *ws, unsigned char *dst, size_t *have, size_t need, int64_t end, int wake_fd)
{
    while (*have < need) {
        if (ws->rpos == ws->rlen) {
            int buffered = mbedtls_ssl_get_bytes_avail(&ws->tls.ssl) > 0;
            int64_t rem = end - tls_now_ms();
            if (rem < 0)
                rem = 0;
            int wait = buffered ? 0 : (rem > INT_MAX ? INT_MAX : (int)rem);
            if (wake_fd < 0) {
                if (!buffered) {
                    int w = tls_wait(&ws->tls, wait);
                    if (w < 0)
                        return errno == EINTR ? 0 : -1;
                    if (w == 0)
                        return 0;
                }
            } else {
                struct pollfd p[2] = {{.fd = ws->tls.net.fd, .events = POLLIN},
                                      {.fd = wake_fd, .events = POLLIN}};
                int w = poll(p, 2, wait);
                if (w < 0)
                    return errno == EINTR ? 0 : -1;
                if (p[1].revents)
                    return 0; // SPEAKING takes priority over another incoming message.
                if (!buffered && !p[0].revents)
                    return 0;
            }
            rem = end - tls_now_ms();
            if (rem < 0)
                rem = 0;
            int r = tls_read_wake(&ws->tls, ws->rbuf, sizeof ws->rbuf,
                                  rem > INT_MAX ? INT_MAX : (int)rem, wake_fd);
            if (r == MBEDTLS_ERR_SSL_WANT_READ)
                return 0;
            if (r <= 0)
                return -1;
            ws->rpos = 0;
            ws->rlen = (size_t)r;
        }
        size_t take = ws->rlen - ws->rpos < need - *have ? ws->rlen - ws->rpos : need - *have;
        memcpy(dst + *have, ws->rbuf + ws->rpos, take);
        ws->rpos += take;
        *have += take;
    }
    return 1;
}

static int prepare_payload(ws_conn *ws)
{
    if (ws->rx_op >= 8) { // control frame, max 125 bytes, may arrive mid-message
        if (ws->rx_frame_len > sizeof ws->rx_ctl)
            return -1;
        ws->rx_have = 0;
        ws->rx_need = (size_t)ws->rx_frame_len;
        ws->rx_stage = 3;
        return 0;
    }
    if (!ws->rx_in_msg) {
        ws->msg_len = 0;
        ws->rx_msg_op = 0;
        ws->rx_in_msg = 1;
    }
    if (ws->rx_op != 0)
        ws->rx_msg_op = ws->rx_op;
    if (ws->rx_frame_len > WS_MAX_MESSAGE - ws->msg_len) { // also keeps msg_len + len + 1 from wrapping
        LOG("ws: message over %zu MiB, dropping the connection", WS_MAX_MESSAGE >> 20);
        return -1;
    }
    if (msg_reserve(ws, ws->msg_len + (size_t)ws->rx_frame_len + 1) != 0)
        return -1;
    ws->rx_have = 0;
    ws->rx_need = (size_t)ws->rx_frame_len;
    ws->rx_stage = 4;
    return 0;
}

int ws_recv_wake(ws_conn *ws, int timeout_ms, int wake_fd)
{
    int64_t end = tls_now_ms() + (timeout_ms > 0 ? timeout_ms : 0);
    for (;;) {
        if (ws->rx_stage == 0) {
            ws->rx_have = 0;
            ws->rx_need = 2;
            ws->rx_stage = 1;
        }
        if (ws->rx_stage == 1) {
            int p = pull_bytes(ws, ws->rx_hdr, &ws->rx_have, 2, end, wake_fd);
            if (p <= 0)
                return p;
            ws->rx_fin = ws->rx_hdr[0] & 0x80;
            ws->rx_op = ws->rx_hdr[0] & 0x0f;
            if (ws->rx_hdr[1] & 0x80) // servers must not mask
                return -1;
            ws->rx_frame_len = ws->rx_hdr[1] & 0x7f;
            if (ws->rx_frame_len >= 126) {
                ws->rx_have = 0;
                ws->rx_need = ws->rx_frame_len == 126 ? 2 : 8;
                ws->rx_stage = 2;
            } else if (prepare_payload(ws) != 0) {
                return -1;
            }
        }
        if (ws->rx_stage == 2) {
            int p = pull_bytes(ws, ws->rx_hdr, &ws->rx_have, ws->rx_need, end, wake_fd);
            if (p <= 0)
                return p;
            uint64_t flen = 0;
            for (size_t i = 0; i < ws->rx_need; i++)
                flen = flen << 8 | ws->rx_hdr[i];
            ws->rx_frame_len = flen;
            if (prepare_payload(ws) != 0)
                return -1;
        }
        if (ws->rx_stage == 3) {
            int p = pull_bytes(ws, ws->rx_ctl, &ws->rx_have, ws->rx_need, end, wake_fd);
            if (p <= 0)
                return p;
            size_t clen = ws->rx_need;
            int op = ws->rx_op;
            ws->rx_stage = 0;
            if (op == WS_PING) {
                ws_send(ws, WS_PONG, ws->rx_ctl, clen);
            } else if (op == WS_CLOSE) {
                ws->close_code = clen >= 2 ? ws->rx_ctl[0] << 8 | ws->rx_ctl[1] : 1005;
                ws->rx_in_msg = 0;
                char reason[65];
                size_t n = clen > 2 ? clen - 2 : 0;
                if (n > 64) n = 64;
                for (size_t i = 0; i < n; ++i) {
                    unsigned char c = ws->rx_ctl[i + 2];
                    reason[i] = c >= 32 && c <= 126 ? (char)c : '?';
                }
                reason[n] = 0;
                LOG("ws: server closed %d (%s)", ws->close_code, reason);
                return WS_CLOSE;
            }
            continue;
        }
        if (ws->rx_stage == 4) {
            int p = pull_bytes(ws, ws->msg + ws->msg_len, &ws->rx_have, ws->rx_need, end, wake_fd);
            if (p <= 0)
                return p;
            ws->msg_len += ws->rx_need;
            ws->rx_stage = 0;
            if (ws->rx_fin) {
                ws->msg[ws->msg_len] = 0; // text messages can be used as C strings
                ws->rx_in_msg = 0;
                return ws->rx_msg_op;
            }
        }
    }
}

void ws_close(ws_conn *ws, uint16_t code)
{
    unsigned char c[2] = {code >> 8, code & 0xff};
    ws_send(ws, WS_CLOSE, c, 2);
    tls_close(&ws->tls);
    free(ws->msg);
    ws->msg = NULL;
    ws->msg_cap = ws->msg_len = 0;
}
