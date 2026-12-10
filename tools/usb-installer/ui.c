// SPDX-License-Identifier: AGPL-3.0-or-later
// USB installer progress page: tiny loopback HTTP/1.0 server (ui.h).
#include "ui.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define UI_REQ_MAX 4096u
#define UI_IO_MS 2000
#define UI_LOG_MAX 40u
#define UI_LOG_LINE 200u
#define UI_TEXT_MAX 200u
#define UI_JSON_CAP 65536u
#ifdef MSG_NOSIGNAL
#define UI_SEND_FLAGS (MSG_DONTWAIT | MSG_NOSIGNAL)
#else
#define UI_SEND_FLAGS MSG_DONTWAIT
#endif

static const char *const step_names[] = {
    "Find package on USB", "Close the Dcord app", "Stop running Dcord", "Unpack",
    "Replace installed app", "Start Dcord", "Register app", "Clean up",
};
_Static_assert(sizeof step_names / sizeof *step_names == UI_STEPS, "step_names mismatch");
static const char *const state_names[] = {"waiting", "running", "done", "failed", "skipped"};

static struct {
    struct { enum ui_state state; char detail[UI_TEXT_MAX + 1]; } steps[UI_STEPS];
    unsigned percent, log_head, log_count;
    int finished, ok, closed;
    char headline[UI_TEXT_MAX + 1], next[UI_TEXT_MAX + 1], log[UI_LOG_MAX][UI_LOG_LINE + 1];
} st;

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
// Serialize shutdown owners: pthread_join must have exactly one caller.
static pthread_mutex_t wait_mu = PTHREAD_MUTEX_INITIALIZER;
static int started, listen_fd = -1;
static unsigned long generation;
static pthread_t server_tid;
static atomic_int stopping;
static char json_buf[UI_JSON_CAP];

static const char ui_html[] =
    "<!doctype html><html><head><meta charset=\"utf-8\"><title>Dcord installer</title><style>"
    "*{box-sizing:border-box}body{margin:0;background:#0d1117;color:#f0f6fc;font:26px/1.4 sans-serif}"
    ".w{max-width:1120px;margin:0 auto;padding:36px 44px}h1{display:inline;font-size:44px;margin:0}"
    ".h{margin:0 0 22px}.v{margin-left:16px;font-size:24px;color:#8b949e}"
    ".b{display:none;margin:0 0 22px;padding:22px 26px;border-radius:14px;border:3px solid}"
    ".b.ok{display:block;background:#102a1d;border-color:#3fb950;color:#eafff0}"
    ".b.err{display:block;background:#331418;border-color:#f85149;color:#ffecec}"
    ".bh{font-size:34px;font-weight:700;margin:0 0 8px}.bn{font-size:26px;margin:0}"
    ".st{background:#161b22;border:2px solid #30363d;border-radius:14px;padding:8px 24px}"
    ".r{display:table;width:100%;padding:13px 0;border-bottom:1px solid #262c36}.r:last-child{border-bottom:0}"
    ".ic{display:table-cell;width:48px;vertical-align:middle}.bd{display:table-cell;vertical-align:middle}"
    ".nm{font-weight:600}.dt{display:none;font-size:21px;color:#9da7b3;margin-top:2px;word-break:break-word}"
    ".s-waiting .nm{color:#8b949e}.s-running .nm{color:#58a6ff}.s-done .nm{color:#3fb950}"
    ".s-failed .nm{color:#f85149}.s-skipped .nm{color:#9da7b3}"
    ".d{display:inline-block;width:30px;height:30px;line-height:26px;text-align:center;border-radius:50%;"
    "font-size:20px;font-weight:700;border:2px solid #484f58;color:#8b949e}"
    ".s-done .d{border-color:#3fb950;background:#133a22;color:#3fb950}"
    ".s-failed .d{border-color:#f85149;background:#3d1619;color:#f85149}.s-skipped .d{border-color:#6e7681;color:#9da7b3}"
    ".sp{display:inline-block;width:30px;height:30px;border:4px solid #26374d;border-top-color:#58a6ff;border-radius:50%;"
    "-webkit-animation:k .9s linear infinite;animation:k .9s linear infinite}"
    "@-webkit-keyframes k{to{-webkit-transform:rotate(360deg)}}@keyframes k{to{transform:rotate(360deg)}}"
    ".pw{display:none;margin-top:16px;background:#161b22;border:2px solid #30363d;border-radius:12px;padding:16px 22px}"
    ".pw.on{display:block}.pl{font-size:22px;margin-bottom:10px;color:#c9d1d9}"
    ".pt{height:22px;background:#21262d;border-radius:11px;overflow:hidden}.pf{height:100%;width:0;background:#58a6ff}"
    ".bar{margin-top:22px}button{font:inherit;font-weight:600;padding:14px 28px;border-radius:10px;border:2px solid #30363d;"
    "background:#21262d;color:#f0f6fc;cursor:pointer;margin-right:16px}"
    "button:focus{outline:4px solid #ffd166;outline-offset:2px}.cl{background:#1f6feb;border-color:#388bfd}"
    ".nt{display:inline-block;font-size:22px;color:#9da7b3;margin-left:8px}"
    "pre{display:none;margin-top:16px;padding:16px 20px;background:#090c10;border:2px solid #30363d;border-radius:12px;"
    "font:19px/1.45 monospace;color:#c9d1d9;white-space:pre-wrap;word-break:break-word;max-height:360px;overflow:auto}"
    "pre.on{display:block}</style></head><body><div class=\"w\">"
    "<div class=\"h\"><h1>Dcord installer</h1><span id=\"ver\" class=\"v\"></span></div>"
    "<div id=\"ban\" class=\"b\"><div id=\"bh\" class=\"bh\"></div><div id=\"bn\" class=\"bn\"></div></div>"
    "<div id=\"steps\" class=\"st\"></div><div id=\"pw\" class=\"pw\"><div id=\"pl\" class=\"pl\">Unpacking: 0%</div>"
    "<div class=\"pt\"><div id=\"pf\" class=\"pf\"></div></div></div>"
    "<div class=\"bar\"><button id=\"cb\" class=\"cl\" type=\"button\">Close</button>"
    "<button id=\"db\" type=\"button\">Show details</button><span id=\"nt\" class=\"nt\"></span></div>"
    "<pre id=\"lg\"></pre></div><script>(function(){var last=null,show=false,closed=false,rows=[];"
    "function $(i){return document.getElementById(i);}"
    "function ic(s){return s===\"running\"?'<span class=\"sp\"></span>':"
    "s===\"done\"?'<span class=\"d\">&#10003;</span>':s===\"failed\"?'<span class=\"d\">&#10007;</span>':"
    "s===\"skipped\"?'<span class=\"d\">&#8211;</span>':'<span class=\"d\">&#9675;</span>';}"
    "function render(s){if(!s)return;$(\"ver\").textContent=s.version||\"\";"
    "var b=$(\"ban\");if(s.finished){b.className=\"b \"+(s.ok?\"ok\":\"err\");"
    "$(\"bh\").textContent=s.headline||(s.ok?\"Install complete\":\"Install failed\");$(\"bn\").textContent=s.next||\"\";}"
    "else{b.className=\"b\";}var box=$(\"steps\"),a=s.steps||[],ur=false,i;"
    "if(rows.length!==a.length){while(box.firstChild)box.removeChild(box.firstChild);rows=[];"
    "for(i=0;i<a.length;i++){var r=document.createElement(\"div\"),c=document.createElement(\"div\"),"
    "d=document.createElement(\"div\"),n=document.createElement(\"div\"),t=document.createElement(\"div\");"
    "c.className=\"ic\";d.className=\"bd\";n.className=\"nm\";t.className=\"dt\";d.appendChild(n);d.appendChild(t);"
    "r.appendChild(c);r.appendChild(d);box.appendChild(r);rows.push({r:r,c:c,n:n,t:t,s:\"\"});}}"
    "for(i=0;i<a.length;i++){var it=a[i],st=it.state||\"waiting\",rw=rows[i];if(i===3&&st===\"running\")ur=true;"
    "if(rw.s!==st){rw.s=st;rw.r.className=\"r s-\"+st;rw.c.innerHTML=ic(st);}"
    "rw.n.textContent=it.name||\"\";rw.t.textContent=it.detail||\"\";rw.t.style.display=it.detail?\"block\":\"none\";}"
    "var p=s.percent||0;if(p>100)p=100;var pw=$(\"pw\");"
    "if(ur||(p>0&&p<100&&!s.finished)){pw.className=\"pw on\";$(\"pl\").textContent=\"Unpacking: \"+p+\"%\";"
    "$(\"pf\").style.width=p+\"%\";}else{pw.className=\"pw\";}"
    "var lg=s.log||[];$(\"lg\").textContent=lg.length?lg.join(\"\\n\"):\"(no log entries yet)\";}"
    "$(\"db\").onclick=function(){show=!show;$(\"lg\").className=show?\"on\":\"\";"
    "$(\"db\").textContent=show?\"Hide details\":\"Show details\";};"
    "$(\"cb\").onclick=function(){var button=$(\"cb\"),x=new XMLHttpRequest(),done=false,timer;"
    "button.disabled=true;$(\"nt\").textContent=\"Closing...\";"
    "function end(ok){if(done)return;done=true;clearTimeout(timer);button.disabled=ok;closed=ok;"
    "$(\"nt\").textContent=ok?\"Installer finished\":\"Close failed. Try again.\";"
    "if(ok){try{window.close();}catch(e){}}}"
    "timer=setTimeout(function(){end(false);x.abort();},2000);"
    "try{x.open(\"POST\",\"/close\",true);x.onreadystatechange=function(){"
    "if(x.readyState===4)end(x.status===200);};x.send(\"\");}catch(e){end(false);}};"
    "function poll(){var x=new XMLHttpRequest();x.open(\"GET\",\"/status?t=\"+(new Date().getTime()),true);"
    "x.timeout=2000;x.onreadystatechange=function(){if(x.readyState!==4)return;"
    "if(x.status===200){try{last=JSON.parse(x.responseText);render(last);if(!closed)$(\"nt\").textContent=\"\";}"
    "catch(e){}setTimeout(poll,700);}else{if((last&&last.finished)||closed){$(\"nt\").textContent=\"Installer finished\";"
    "return;}setTimeout(poll,700);}};x.send(null);}poll();})();</script></body></html>";

static int64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void copy_str(char *dst, size_t cap, const char *src)
{
    size_t i = 0;
    if (src) while (i + 1 < cap && src[i]) { dst[i] = src[i]; i++; }
    dst[i] = '\0';
}

static int set_nonblock(int fd)
{
    int fl = fcntl(fd, F_GETFL, 0), nb = 1;
    if (fl >= 0 && fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0) return 0;
    return ioctl(fd, FIONBIO, &nb);
}

struct jbuf { char *p; size_t len, cap; };

static void jb_add(struct jbuf *b, const char *s, size_t n)
{
    if (b->len + 1 >= b->cap) return;
    if (n > b->cap - 1 - b->len) n = b->cap - 1 - b->len;
    memcpy(b->p + b->len, s, n);
    b->p[b->len += n] = '\0';
}
static void jb_puts(struct jbuf *b, const char *s) { jb_add(b, s, strlen(s)); }

static void jb_str(struct jbuf *b, const char *s)
{
    static const char hex[] = "0123456789abcdef", sp[] = "\"\\\b\f\n\r\t", mp[] = "\"\\bfnrt";
    jb_add(b, "\"", 1);
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        unsigned char c = *p;
        const char *m = strchr(sp, (int)c);
        if (m) { char e[2] = {'\\', mp[m - sp]}; jb_add(b, e, 2); }
        else if (c < 0x20 || c == 0x7f) { char e[6] = {'\\', 'u', '0', '0', hex[c >> 4], hex[c & 0xf]}; jb_add(b, e, 6); }
        else { char ch = (char)c; jb_add(b, &ch, 1); }
    }
    jb_add(b, "\"", 1);
}

static size_t build_status_json(void)
{
    struct jbuf b = {.p = json_buf, .len = 0, .cap = sizeof json_buf};
    char num[16];
    pthread_mutex_lock(&mu);
    jb_puts(&b, "{\"steps\":[");
    for (unsigned i = 0; i < UI_STEPS; i++) {
        enum ui_state s = st.steps[i].state;
        jb_puts(&b, i ? ",{\"name\":" : "{\"name\":"); jb_str(&b, step_names[i]);
        jb_puts(&b, ",\"state\":"); jb_str(&b, (unsigned)s <= UI_SKIPPED ? state_names[s] : "waiting");
        jb_puts(&b, ",\"detail\":"); jb_str(&b, st.steps[i].detail); jb_add(&b, "}", 1);
    }
    int nn = snprintf(num, sizeof num, "%u", st.percent);
    jb_puts(&b, "],\"percent\":");
    if (nn > 0 && (size_t)nn < sizeof num) jb_add(&b, num, (size_t)nn);
    jb_puts(&b, st.finished ? ",\"finished\":true" : ",\"finished\":false");
    jb_puts(&b, st.ok ? ",\"ok\":true,\"headline\":" : ",\"ok\":false,\"headline\":");
    jb_str(&b, st.headline); jb_puts(&b, ",\"next\":"); jb_str(&b, st.next); jb_puts(&b, ",\"log\":[");
    for (unsigned i = 0; i < st.log_count; i++) {
        if (i) jb_add(&b, ",", 1);
        jb_str(&b, st.log[(st.log_head + i) % UI_LOG_MAX]);
    }
    jb_puts(&b, "],\"version\":\"\"}");
    pthread_mutex_unlock(&mu);
    return b.len;
}

static int poll_fd(int fd, short events, int64_t deadline)
{
    for (;;) {
        if (atomic_load(&stopping)) return -1;
        int64_t left = deadline - mono_ms();
        if (left <= 0) return -1;
        struct pollfd p = {.fd = fd, .events = events, .revents = 0};
        int rc = poll(&p, 1, left > 100 ? 100 : (int)left);
        if (rc < 0) { if (errno == EINTR) continue; return -1; }
        if (rc == 0) continue;
        if (p.revents & POLLNVAL) return -1;
        if ((events & POLLOUT) && (p.revents & (POLLERR | POLLHUP))) return -1;
        if ((events & POLLIN) && !(p.revents & (POLLIN | POLLHUP))) return -1;
        return 0;
    }
}

static int send_all(int fd, const void *data, size_t len, int64_t deadline)
{
    for (const char *p = data; len > 0;) {
        if (poll_fd(fd, POLLOUT, deadline) != 0) return -1;
        ssize_t n = send(fd, p, len, UI_SEND_FLAGS);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n <= 0) return -1;
        p += n; len -= (size_t)n;
    }
    return 0;
}

static void send_reply(int fd, const char *status, const char *type, const void *body, size_t len, int64_t dl)
{
    char head[256];
    int n = snprintf(head, sizeof head,
                     "HTTP/1.0 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                     "Cache-Control: no-store\r\nPragma: no-cache\r\nConnection: close\r\n\r\n",
                     status, type, len);
    if (n > 0 && (size_t)n < sizeof head && send_all(fd, head, (size_t)n, dl) == 0 && len > 0)
        (void)send_all(fd, body, len, dl);
}

static int read_request(int fd, char *buf, size_t max_bytes, int64_t deadline)
{
    size_t used = 0;
    buf[0] = '\0';
    while (used < max_bytes) {
        if (poll_fd(fd, POLLIN, deadline) != 0) return 0;
        ssize_t n = recv(fd, buf + used, max_bytes - used, MSG_DONTWAIT);
        if (n < 0) { if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue; return 0; }
        if (n == 0 || memchr(buf + used, '\0', (size_t)n) != NULL) return 0;
        buf[used += (size_t)n] = '\0';
        if (strstr(buf, "\r\n\r\n") != NULL || strstr(buf, "\n\n") != NULL) return (int)used;
    }
    return -1;
}

static void handle_client(int fd)
{
    char req[UI_REQ_MAX + 1];
    int r = read_request(fd, req, UI_REQ_MAX, mono_ms() + UI_IO_MS);
    if (r == 0) return;
    int64_t dl = mono_ms() + UI_IO_MS;
    char *eol = r > 0 ? strchr(req, '\n') : NULL;
    if (eol) { if (eol > req && eol[-1] == '\r') eol[-1] = '\0'; *eol = '\0'; }
    char *sp1 = r > 0 ? strchr(req, ' ') : NULL, *sp2 = sp1 ? strchr(sp1 + 1, ' ') : NULL;
    if (r < 0 || !sp1 || !sp2 || strncmp(sp2 + 1, "HTTP/", 5) != 0) {
        send_reply(fd, "400 Bad Request", "text/plain; charset=utf-8", "Bad request\n", 12, dl);
        return;
    }
    *sp1 = *sp2 = '\0';
    char *path = sp1 + 1, *q = strchr(path, '?');
    if (q) *q = '\0';
    if (strcmp(req, "GET") == 0 && strcmp(path, "/") == 0) {
        send_reply(fd, "200 OK", "text/html; charset=utf-8", ui_html, sizeof ui_html - 1, dl);
    } else if (strcmp(req, "GET") == 0 && strcmp(path, "/status") == 0) {
        size_t jlen = build_status_json();
        send_reply(fd, "200 OK", "application/json; charset=utf-8", json_buf, jlen, dl);
    } else if ((strcmp(req, "POST") == 0 || strcmp(req, "GET") == 0) && strcmp(path, "/close") == 0) {
        send_reply(fd, "200 OK", "application/json; charset=utf-8", "{\"ok\":true}", 11, dl);
        pthread_mutex_lock(&mu);
        st.closed = 1;
        pthread_mutex_unlock(&mu);
    } else {
        send_reply(fd, "404 Not Found", "text/plain; charset=utf-8", "Not found\n", 10, dl);
    }
}

static void *server_main(void *arg)
{
    (void)arg;
    int lfd = listen_fd;
    while (!atomic_load(&stopping)) {
        struct pollfd p = {.fd = lfd, .events = POLLIN, .revents = 0};
        int rc = poll(&p, 1, 100);
        if (rc < 0) { if (errno == EINTR) continue; break; }
        if (rc == 0) continue;
        if (p.revents & (POLLERR | POLLHUP | POLLNVAL)) break;
        int cfd = accept(lfd, NULL, NULL);
        if (cfd < 0) {
            if (atomic_load(&stopping)) break;
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK ||
                errno == ECONNABORTED || errno == EMFILE || errno == ENFILE) continue;
            break;
        }
        if (set_nonblock(cfd) != 0) { close(cfd); continue; }
#ifdef SO_NOSIGPIPE
        // BSD sockets lack MSG_NOSIGNAL on some targets.
        int yes = 1;
        if (setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof yes) != 0) {
            close(cfd); continue;
        }
#endif
        handle_client(cfd);
        close(cfd);
    }
    return NULL;
}

int ui_start(void)
{
    pthread_mutex_lock(&mu);
    if (started) { pthread_mutex_unlock(&mu); errno = EADDRINUSE; return -1; }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { int error = errno; pthread_mutex_unlock(&mu); errno = error; return -1; }
    int yes = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
    if (set_nonblock(fd) != 0) {
        int error = errno;
        close(fd); pthread_mutex_unlock(&mu); errno = error; return -1;
    }
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
#ifndef __linux__
    addr.sin_len = sizeof addr;
#endif
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((uint16_t)UI_PORT);
    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0 || listen(fd, 8) != 0) {
        int error = errno;
        close(fd); pthread_mutex_unlock(&mu); errno = error; return -1;
    }
    pthread_attr_t attr;
    int rc = pthread_attr_init(&attr);
    if (rc != 0) { close(fd); pthread_mutex_unlock(&mu); errno = rc; return -1; }
    rc = pthread_attr_setstacksize(&attr, 256 * 1024);
    if (rc != 0) {
        pthread_attr_destroy(&attr); close(fd); pthread_mutex_unlock(&mu); errno = rc; return -1;
    }
    st.closed = 0;
    listen_fd = fd;
    atomic_store(&stopping, 0);
    rc = pthread_create(&server_tid, &attr, server_main, NULL);
    pthread_attr_destroy(&attr);
    if (rc != 0) { listen_fd = -1; close(fd); pthread_mutex_unlock(&mu); errno = rc; return -1; }
    generation++;
    started = 1;
    pthread_mutex_unlock(&mu);
    return 0;
}

void ui_step(enum ui_step step, enum ui_state state, const char *detail)
{
    if ((unsigned)step >= UI_STEPS || (unsigned)state > UI_SKIPPED) return;
    pthread_mutex_lock(&mu);
    st.steps[step].state = state;
    copy_str(st.steps[step].detail, sizeof st.steps[step].detail, detail);
    pthread_mutex_unlock(&mu);
}

void ui_progress(unsigned percent)
{
    pthread_mutex_lock(&mu);
    st.percent = percent > 100u ? 100u : percent;
    pthread_mutex_unlock(&mu);
}

void ui_log(const char *line)
{
    if (!line) return;
    pthread_mutex_lock(&mu);
    unsigned idx = st.log_count == UI_LOG_MAX ? st.log_head : (st.log_head + st.log_count) % UI_LOG_MAX;
    if (st.log_count == UI_LOG_MAX) st.log_head = (st.log_head + 1u) % UI_LOG_MAX;
    else st.log_count++;
    copy_str(st.log[idx], sizeof st.log[idx], line);
    pthread_mutex_unlock(&mu);
}

void ui_finish(int ok, const char *headline, const char *next_step)
{
    pthread_mutex_lock(&mu);
    st.finished = 1;
    st.ok = ok ? 1 : 0;
    copy_str(st.headline, sizeof st.headline, headline);
    copy_str(st.next, sizeof st.next, next_step);
    pthread_mutex_unlock(&mu);
}

void ui_wait_closed(unsigned timeout_ms)
{
    int64_t deadline = mono_ms() + timeout_ms;
    pthread_mutex_lock(&mu);
    if (!started) {
        pthread_mutex_unlock(&mu);
        return;
    }
    unsigned long current = generation;
    // Short monotonic waits also work on targets without condattr_setclock.
    while (started && generation == current && !st.closed && !atomic_load(&stopping)) {
        int64_t left = deadline - mono_ms();
        if (left <= 0) break;
        pthread_mutex_unlock(&mu);
        (void)poll(NULL, 0, left > 50 ? 50 : (int)left);
        pthread_mutex_lock(&mu);
    }
    pthread_mutex_unlock(&mu);
    pthread_mutex_lock(&wait_mu);
    pthread_mutex_lock(&mu);
    if (!started || generation != current) {
        pthread_mutex_unlock(&mu);
        pthread_mutex_unlock(&wait_mu);
        return;
    }
    pthread_t tid = server_tid;
    int fd = listen_fd;
    atomic_store(&stopping, 1);
    pthread_mutex_unlock(&mu);
    if (fd >= 0) (void)shutdown(fd, SHUT_RDWR);
    (void)pthread_join(tid, NULL);
    pthread_mutex_lock(&mu);
    if (listen_fd >= 0) { close(listen_fd); listen_fd = -1; }
    started = 0;
    memset(&st, 0, sizeof st);
    pthread_mutex_unlock(&mu);
    pthread_mutex_unlock(&wait_mu);
}
