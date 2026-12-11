// SPDX-License-Identifier: AGPL-3.0-or-later
// Standalone host socket tests; no SDK, package files, or device needed.
#include "ui.h"

#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "test_ui:%d: failed: %s (errno=%d)\n", __LINE__, #c, errno); \
    exit(1); } } while (0)

static int64_t now_ms(void)
{
    struct timespec ts;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static struct sockaddr_in address(uint32_t ip)
{
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
#ifndef __linux__
    a.sin_len = sizeof a;
#endif
    a.sin_family = AF_INET;
    a.sin_port = htons(UI_PORT);
    a.sin_addr.s_addr = htonl(ip);
    return a;
}

static int connect_ui(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    struct timeval tv = {.tv_sec = 4};
    CHECK(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) == 0);
    CHECK(setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv) == 0);
    struct sockaddr_in a = address(INADDR_LOOPBACK);
    CHECK(connect(fd, (struct sockaddr *)&a, sizeof a) == 0);
    return fd;
}

static void send_bytes(int fd, const char *p, size_t len)
{
    while (len) {
        ssize_t n = send(fd, p, len, 0);
        if (n < 0 && errno == EINTR) continue;
        CHECK(n > 0);
        p += n;
        len -= (size_t)n;
    }
}

static char response[70000];

static const char *read_reply(int fd, const char *status, const char *type)
{
    size_t used = 0;
    int64_t deadline = now_ms() + 4000;
    for (;;) {
        int64_t left = deadline - now_ms();
        CHECK(left > 0);
        struct pollfd p = {.fd = fd, .events = POLLIN};
        int rc = poll(&p, 1, (int)left);
        if (rc < 0 && errno == EINTR) continue;
        CHECK(rc > 0);
        CHECK(used + 1 < sizeof response);
        ssize_t n = recv(fd, response + used, sizeof response - used - 1, 0);
        if (n < 0 && errno == EINTR) continue;
        CHECK(n >= 0);
        if (!n) break;
        used += (size_t)n;
    }
    close(fd);
    response[used] = '\0';
    CHECK(strncmp(response, status, strlen(status)) == 0);
    const char *body = strstr(response, "\r\n\r\n");
    CHECK(body != NULL);
    body += 4;
    const char *length = strstr(response, "\r\nContent-Length: ");
    CHECK(length != NULL && length < body);
    CHECK(strtoul(length + strlen("\r\nContent-Length: "), NULL, 10) ==
          used - (size_t)(body - response));
    CHECK(strstr(response, type) != NULL);
    CHECK(strstr(response, "Cache-Control: no-store\r\n") != NULL);
    return body;
}

static const char *request(const char *method, const char *path,
                           const char *status, const char *type)
{
    char req[256];
    int n = snprintf(req, sizeof req,
                     "%s %s HTTP/1.0\r\nHost: 127.0.0.1\r\nContent-Length: 0\r\n\r\n",
                     method, path);
    CHECK(n > 0 && (size_t)n < sizeof req);
    int fd = connect_ui();
    send_bytes(fd, req, (size_t)n);
    return read_reply(fd, status, type);
}

static const char *status_json(void)
{
    return request("GET", "/status?t=123", "HTTP/1.0 200 OK\r\n",
                   "Content-Type: application/json;");
}

// Independent grammar check: complete JSON, valid escapes, no raw control bytes.
static void json_ws(const char **p)
{
    while (**p && strchr(" \t\r\n", **p)) ++*p;
}

static void json_string(const char **p)
{
    CHECK(*(*p)++ == '"');
    while (**p != '"') {
        unsigned char c = (unsigned char)*(*p)++;
        CHECK(c >= 0x20);
        if (c == '\\') {
            char e = *(*p)++;
            CHECK(e != '\0');
            if (e == 'u') {
                for (int i = 0; i < 4; i++) {
                    CHECK(**p && strchr("0123456789abcdefABCDEF", **p));
                    ++*p;
                }
            } else CHECK(strchr("\"\\/bfnrt", e) != NULL);
        }
    }
    ++*p;
}

static void json_value(const char **p, unsigned depth)
{
    CHECK(depth < 16);
    json_ws(p);
    char c = **p;
    if (c == '"') json_string(p);
    else if (c == '{' || c == '[') {
        char end = c == '{' ? '}' : ']';
        ++*p;
        json_ws(p);
        if (**p != end) for (;;) {
            if (c == '{') {
                json_string(p);
                json_ws(p);
                CHECK(*(*p)++ == ':');
            }
            json_value(p, depth + 1);
            json_ws(p);
            if (**p != ',') break;
            ++*p;
            json_ws(p);
        }
        CHECK(*(*p)++ == end);
    } else if (c >= '0' && c <= '9') {
        do { ++*p; } while (**p >= '0' && **p <= '9');
    } else {
        const char *literal = c == 't' ? "true" : c == 'f' ? "false" : "null";
        CHECK(strncmp(*p, literal, strlen(literal)) == 0);
        *p += strlen(literal);
    }
}

static void check_json(const char *p)
{
    json_value(&p, 0);
    json_ws(&p);
    CHECK(*p == '\0');
}

static void check_loopback_only(void)
{
    // Same port on another loopback address must be free. A wildcard listener
    // would conflict, even though requests to 127.0.0.1 also succeeded.
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    struct sockaddr_in a = address(0x7f000002u);
    CHECK(bind(fd, (struct sockaddr *)&a, sizeof a) == 0);
    close(fd);
}

static void *waiter(void *arg)
{
    (void)arg;
    ui_wait_closed(10000);
    return NULL;
}

static void *updates(void *arg)
{
    (void)arg;
    for (unsigned i = 0; i < 1000; i++) {
        ui_step(UI_UNPACK, UI_RUNNING, "Concurrent update");
        ui_progress(i);
        ui_log("Concurrent log");
    }
    return NULL;
}

static void check_close(const char *method)
{
    pthread_t a, b;
    CHECK(pthread_create(&a, NULL, waiter, NULL) == 0);
    CHECK(pthread_create(&b, NULL, waiter, NULL) == 0);
    CHECK(poll(NULL, 0, 100) == 0);
    int64_t start = now_ms();
    CHECK(strcmp(request(method, "/close", "HTTP/1.0 200 OK\r\n",
                         "Content-Type: application/json;"), "{\"ok\":true}") == 0);
    CHECK(pthread_join(a, NULL) == 0);
    CHECK(pthread_join(b, NULL) == 0);
    CHECK(now_ms() - start < 1500);
}

int main(void)
{
    // Catch regressions that hang even outside the socket helper deadlines.
    alarm(30);
    CHECK(ui_start() == 0);
    CHECK(ui_start() == -1);
    check_loopback_only();
    const char *html = request("GET", "/", "HTTP/1.0 200 OK\r\n",
                               "Content-Type: text/html;");
    CHECK(strncmp(html, "<!doctype html>", 15) == 0);
    CHECK(strstr(html, "Dcord installer") && strstr(html, "XMLHttpRequest"));
    CHECK(strstr(html, "<script>") && strstr(html, "</html>"));
    CHECK(strstr(html, "Show details") && strstr(html, ">Close</button>"));
    CHECK(!strstr(html, "fetch(") && !strstr(html, "=>") && !strchr(html, '`'));
    CHECK(!strstr(html, "let ") && !strstr(html, "const "));
    const char *j = status_json();
    check_json(j);
    CHECK(strstr(j, "\"finished\":false") && strstr(j, "\"percent\":0"));
    const char special[] = "quote\" slash\\\b\f\n\r\t\001\037\177";
    const char escaped[] = "quote\\\" slash\\\\\\b\\f\\n\\r\\t\\u0001\\u001f\\u007f";
    ui_step(UI_FIND, UI_DONE, special);
    ui_step(UI_APP, UI_SKIPPED, NULL);
    ui_step(UI_CORE, UI_FAILED, "Failed core");
    ui_step(UI_UNPACK, UI_RUNNING, "Working");
    ui_step((enum ui_step)-1, UI_DONE, "invalid");
    ui_step(UI_FIND, (enum ui_state)-1, "invalid");
    ui_progress(42);
    ui_log(NULL);
    ui_log(special);
    ui_finish(1, special, special);
    j = status_json();
    check_json(j);
    CHECK(strstr(j, "\"percent\":42") && strstr(j, "\"finished\":true,\"ok\":true"));
    CHECK(strstr(j, "\"state\":\"done\",\"detail\":\"quote"));
    CHECK(strstr(j, "\"state\":\"skipped\",\"detail\":\"\""));
    CHECK(strstr(j, "\"state\":\"failed\"") && strstr(j, "\"state\":\"running\""));
    const char *p = j;
    unsigned count = 0;
    while ((p = strstr(p, escaped)) != NULL) { count++; p += strlen(escaped); }
    CHECK(count == 4); // detail, headline, next step, log
    ui_finish(0, "Failed", "Try again");
    ui_progress(999);
    for (unsigned i = 0; i < 45; i++) {
        char line[32];
        snprintf(line, sizeof line, "tail-%02u", i);
        ui_log(line);
    }
    j = status_json();
    check_json(j);
    CHECK(strstr(j, "\"ok\":false,\"headline\":\"Failed\",\"next\":\"Try again\""));
    CHECK(strstr(j, "\"percent\":100"));
    CHECK(strstr(j, "\"log\":[\"tail-05\",") && strstr(j, "\"tail-44\"]"));
    CHECK(!strstr(j, "tail-04"));
    // Worst-case bounded escaping must still produce complete JSON.
    char long_text[401];
    memset(long_text, 1, sizeof long_text - 1);
    long_text[sizeof long_text - 1] = '\0';
    for (unsigned i = 0; i < UI_STEPS; i++) ui_step(i, UI_DONE, long_text);
    for (unsigned i = 0; i < 40; i++) ui_log(long_text);
    ui_finish(1, long_text, long_text);
    check_json(status_json());
    pthread_t writer;
    CHECK(pthread_create(&writer, NULL, updates, NULL) == 0);
    for (unsigned i = 0; i < 10; i++) check_json(status_json());
    CHECK(pthread_join(writer, NULL) == 0);
    request("GET", "/missing", "HTTP/1.0 404 Not Found\r\n", "text/plain;");
    int fd = connect_ui();
    send_bytes(fd, "broken\r\n\r\n", 10);
    read_reply(fd, "HTTP/1.0 400 Bad Request\r\n", "text/plain;");
    char oversized[4096];
    memset(oversized, 'x', sizeof oversized);
    fd = connect_ui();
    send_bytes(fd, oversized, sizeof oversized);
    read_reply(fd, "HTTP/1.0 400 Bad Request\r\n", "text/plain;");
    fd = connect_ui();
    send_bytes(fd, "GET /status HTTP/1.0\r\n", strlen("GET /status HTTP/1.0\r\n"));
    int64_t start = now_ms();
    char byte;
    CHECK(recv(fd, &byte, 1, 0) == 0);
    CHECK(now_ms() - start < 3500);
    close(fd);
    check_json(status_json());
    check_close("POST");
    CHECK(ui_start() == 0);
    check_json(status_json());
    CHECK(strstr(response, "\"finished\":false"));
    ui_finish(0, "Failure", "Retry");
    check_close("GET");
    // No browser ever opens this run: timeout must still stop/join listener.
    CHECK(ui_start() == 0);
    ui_finish(1, "Done", "Close browser");
    start = now_ms();
    ui_wait_closed(150);
    CHECK(now_ms() - start >= 120 && now_ms() - start < 1000);
    // Shutdown must interrupt an incomplete client, not wait its full IO timeout.
    CHECK(ui_start() == 0);
    fd = connect_ui();
    send_bytes(fd, "GET /", 5);
    start = now_ms();
    ui_wait_closed(150);
    CHECK(now_ms() - start < 1000);
    close(fd);
    ui_wait_closed(0);
    CHECK(ui_start() == 0);
    ui_wait_closed(0);
    alarm(0);
    puts("test_ui: all checks passed");
    return 0;
}
