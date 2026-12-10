// SPDX-License-Identifier: AGPL-3.0-or-later
// Built with -std=gnu11 (see Makefile): the PS5 headers need the BSD names visible.
#include "pkg.h"
#include "ui.h"
#include "../../src/update_guard.h"
#include "../../src/data_path_errors.h"

#include <arpa/inet.h>
#include <pthread.h>
#include <unistd.h>
#include <netinet/in.h>
#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>

#include <cJSON.h>

#ifdef __PROSPERO__
#include <ps5/klog.h>
#endif

#define INSTALL "/data/homebrew/" PKG_TITLE
#define STAGE "/data/homebrew/." PKG_TITLE ".install"
#define OLD "/data/homebrew/." PKG_TITLE ".old"
#define STATE_DIR "/data/homebrew/.dcord-installer"
#define LOG_PATH STATE_DIR "/installer.log"
#define FS_CALL(call) (errno = 0, (call))
#define HTTP_CAP (256 * 1024)

static FILE *log_file;
static int page_started, browser_mode;
static char last_cause[768];

#ifdef __PROSPERO__
int sceSystemServiceLaunchWebBrowser(const char *, void *);
int sceKernelSetProcessName(const char *name);
#endif

static void message(int toast, const char *fmt, ...)
{
    int saved_errno = errno;
    char message[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(message, sizeof message, fmt, ap);
    va_end(ap);
    if (!toast)
        snprintf(last_cause, sizeof last_cause, "%s%s%s",
                 saved_errno ? strerror(saved_errno) : "", saved_errno ? ": " : "", message);
    if (page_started) ui_log(message);
    fprintf(stderr, "Dcord installer: %s\n", message);
#ifdef __PROSPERO__
    klog_printf("Dcord installer: %s\n", message);
#endif
    if (log_file) {
        fprintf(log_file, "%lld Dcord installer: %s\n", (long long)time(NULL), message);
        fflush(log_file);
    }
#ifdef __PROSPERO__
    if (!toast || (browser_mode && toast < 3)) { errno = saved_errno; return; }
    struct notification { char reserved[45]; char message[3075]; } req = {0};
    extern int sceKernelSendNotificationRequest(int, struct notification *, size_t, int);
    snprintf(req.message, sizeof req.message, "%s%s",
             toast == 2 || toast == 4 ? "" : "Dcord installer: ", message);
    sceKernelSendNotificationRequest(0, &req, sizeof req, 0);
#else
    (void)toast;
#endif
    errno = saved_errno;
}

#define report(...) message(1, __VA_ARGS__)
#define detail(...) message(0, __VA_ARGS__)

static int directory(const char *path)
{
    struct stat st;
    if (FS_CALL(mkdir(path, 0777)) != 0 && errno != EEXIST) return -1;
    if (FS_CALL(lstat(path, &st)) != 0) return -1;
    if (!S_ISDIR(st.st_mode)) { errno = ENOTDIR; return -1; }
    return 0;
}

// Use path-based metadata/removal: PS5 *at stubs may fail without errno.
// Open directories without following symlinks; work paths belong to this installer.
static int remove_tree(const char *path)
{
    struct stat st;
    if (FS_CALL(lstat(path, &st)) != 0)
        return data_path_absent_error(errno) ? 0 : -1;
    if (!S_ISDIR(st.st_mode)) return FS_CALL(unlink(path));
    int fd = FS_CALL(open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    DIR *d = fd >= 0 ? FS_CALL(fdopendir(fd)) : NULL;
    if (!d) {
        if (fd >= 0) close(fd);
        return -1;
    }
    int rc = 0;
    for (;;) {
        struct dirent *e = FS_CALL(readdir(d));
        if (!e) { if (errno) rc = -1; break; }
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char child[1024];
        int n = snprintf(child, sizeof child, "%s/%s", path, e->d_name);
        if (n < 0 || (size_t)n >= sizeof child || remove_tree(child) != 0) { rc = -1; break; }
    }
    if (FS_CALL(closedir(d)) != 0) rc = -1;
    return rc == 0 ? FS_CALL(rmdir(path)) : -1;
}

static int sync_dir(const char *path)
{
    int fd = FS_CALL(open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    if (fd < 0) return -1;
    int rc = FS_CALL(fsync(fd));
    if (FS_CALL(close(fd)) != 0) rc = -1;
    return rc;
}

// Match updater policy: unsupported flock is tolerated, contention is not.
static int lock_app(const char *path, int *guard)
{
    *guard = FS_CALL(update_guard_open(path, LOCK_EX | LOCK_NB));
    if (*guard >= 0) return 0;
    int error = errno;
    detail("App folder lock %s: rc=0xffffffff errno=%d (%s)%s", path, error,
           strerror(error), error == EWOULDBLOCK || error == EAGAIN ? "" : "; cannot lock, continuing");
    return error == EWOULDBLOCK || error == EAGAIN ? -1 : 0;
}

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

#ifdef __PROSPERO__
// Keep retry logs bounded even when the same service error repeats.
static void launch_error(const char *step, int rc, int error, int *seen, unsigned *count)
{
    for (unsigned i = 0; i < *count; i++) if (seen[i] == rc) return;
    if (*count < 31) seen[(*count)++] = rc;
    detail("%s: rc=0x%08x errno=%d (%s)", step, (unsigned)rc, error, strerror(error));
}
#endif

static void open_browser(int quiet)
{
#ifdef __PROSPERO__
    errno = 0;
    void *lib = dlopen("libSceUserService.sprx", RTLD_NOW);
    if (!lib) {
        int error = errno;
        const char *why = dlerror();
        detail("dlopen libSceUserService: rc=0x0 errno=%d (%s)", error, why ? why : "no loader detail");
    }
    int (*initialize)(void *) = lib ? (int (*)(void *))dlsym(lib, "sceUserServiceInitialize") : NULL;
    int (*foreground)(int *) = lib ? (int (*)(int *))dlsym(lib, "sceUserServiceGetForegroundUser") : NULL;
    int (*terminate)(void) = lib ? (int (*)(void))dlsym(lib, "sceUserServiceTerminate") : NULL;
    if (lib && (!initialize || !foreground || !terminate))
        detail("UserService symbols unavailable: rc=0x0 errno=%d; retrying browser directly", errno);
    int init_seen[31], user_seen[31], browser_seen[31];
    unsigned init_count = 0, user_count = 0, browser_count = 0;
    int owned = 0, ready = 0;
    // NULL browser options select the physical foreground user, never the sender.
    int64_t until = now_ms() + 30000;
    for (;;) {
        int user = -1, can_launch = 1;
        if (initialize && foreground && terminate) {
            if (!ready) {
                errno = 0;
                int rc = initialize(NULL), error = errno;
                owned = rc == 0;
                ready = owned || (unsigned)rc == 0x80960003;
                if (!ready) launch_error("sceUserServiceInitialize", rc, error, init_seen, &init_count);
            }
            can_launch = ready;
            if (ready) {
                errno = 0;
                int rc = foreground(&user), error = errno;
                can_launch = rc == 0 && user >= 0;
                if (!can_launch) launch_error("sceUserServiceGetForegroundUser (no foreground user)",
                                              rc, error, user_seen, &user_count);
            }
        }
        if (can_launch) {
            errno = 0;
            int rc = sceSystemServiceLaunchWebBrowser(UI_URL, NULL), error = errno;
            if (rc == 0) { browser_mode = 1; detail("Browser opened: rc=0x00000000"); break; }
            launch_error("sceSystemServiceLaunchWebBrowser", rc, error, browser_seen, &browser_count);
        }
        if (now_ms() >= until) break;
        sleep(1);
    }
    if (owned) {
        errno = 0;
        int rc = terminate(), error = errno;
        if (rc != 0) detail("sceUserServiceTerminate: rc=0x%08x errno=%d", (unsigned)rc, error);
    }
    if (lib) dlclose(lib);
    if (!browser_mode && !quiet)
        message(3, "open " UI_URL " in the browser to see progress");
#else
    (void)quiet;
#endif
}

static int app_running(void)
{
    DIR *d = opendir("/mnt/sandbox");
    if (!d) return -1;
    int running = 0;
    for (;;) {
        errno = 0;
        struct dirent *e = readdir(d);
        if (!e) { if (errno) running = -1; break; }
        if (strncmp(e->d_name, PKG_TITLE "_", 10)) continue;
        char path[320];
        snprintf(path, sizeof path, "/mnt/sandbox/%s/app0", e->d_name);
        struct stat st;
        if (FS_CALL(stat(path, &st)) == 0) { running = 1; break; }
        if (!data_path_absent_error(errno)) { running = -1; break; }
    }
    int error = errno;
    closedir(d);
    errno = error;
    return running;
}

static int app_stayed_open;
static int wait_app(void)
{
    detail("Checking whether Dcord is closed");
    int64_t until = now_ms() + 120000, closed_since = 0;
    int told = 0;
    while (now_ms() < until) {
        int running = app_running();
        if (running < 0) { detail("Cannot check Dcord sandbox; installation stopped"); return -1; }
        if (!running) {
            if (!closed_since) closed_since = now_ms();
            if (now_ms() - closed_since >= 3000) return 0;
        } else {
            closed_since = 0;
            if (!told) {
                ui_step(UI_APP, UI_WAITING, "Close the Dcord app to continue");
                report("Close the Dcord app to continue");
                told = 1;
            }
        }
        sleep(1);
    }
    errno = 0;
    detail("Dcord is still open after 2 minutes; installation stopped");
    app_stayed_open = 1;
    return -1;
}

static int close_app(void)
{
    ui_step(UI_APP, UI_RUNNING, "Closing Dcord");
    detail("Closing Dcord");
    int running = app_running();
    if (running < 0) {
        detail("app_running: rc=0xffffffff errno=%d (%s)", errno, strerror(errno));
        return -1;
    }
    if (!running) return wait_app();
#ifdef __PROSPERO__
    errno = 0;
    void *lib = dlopen("libSceSystemService.sprx", RTLD_NOW);
    if (!lib) {
        int error = errno;
        const char *why = dlerror();
        detail("dlopen libSceSystemService: rc=0x0 errno=%d (%s)", error, why ? why : "no loader detail");
    }
    int (*get_id)(const char *) = lib ? (int (*)(const char *))dlsym(lib, "sceLncUtilGetAppId") : NULL;
    int (*kill_app)(unsigned) = lib ? (int (*)(unsigned))dlsym(lib, "sceLncUtilKillApp") : NULL;
    int (*kill_system)(int, int, int, int) = lib ?
        (int (*)(int, int, int, int))dlsym(lib, "sceSystemServiceKillApp") : NULL;
    if (get_id && (kill_app || kill_system)) {
        errno = 0;
        int id = get_id(PKG_TITLE), error = errno;
        if (id < 0) detail("sceLncUtilGetAppId(" PKG_TITLE "): rc=0x%08x errno=%d", (unsigned)id, error);
        else {
            errno = 0;
            int rc = kill_app ? kill_app((unsigned)id) : kill_system(id, -1, 0, 0);
            error = errno;
            if (rc != 0) detail("%s: rc=0x%08x errno=%d", kill_app ? "sceLncUtilKillApp" :
                                 "sceSystemServiceKillApp", (unsigned)rc, error);
            else {
                int64_t until = now_ms() + 15000;
                do {
                    running = app_running();
                    if (!running) { dlclose(lib); return 0; }
                    if (running < 0) {
                        detail("app_running: rc=0xffffffff errno=%d (%s)", errno, strerror(errno));
                        dlclose(lib);
                        return -1;
                    }
                    sleep(1);
                } while (now_ms() < until);
                detail("Dcord close timed out: rc=0xffffffff errno=%d", ETIMEDOUT);
            }
        }
    } else detail("Dcord close API unavailable: rc=0x0 errno=%d; asking user to close app", errno);
    if (lib) dlclose(lib);
#endif
    ui_step(UI_APP, UI_WAITING, "Close the Dcord app to continue");
    return wait_app();
}

static int socket_timeout(int fd, int64_t until)
{
    int64_t left = until - now_ms();
    if (left <= 0) return -1;
    struct timeval tv = {.tv_sec = (long)(left / 1000), .tv_usec = (long)(left % 1000) * 1000};
    return setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv) == 0 &&
           setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) == 0 ? 0 : -1;
}

// -2 means confirmed connection refused; other errors must not be mistaken for
// a stopped core. Timeouts also bound PS5 sockets where O_NONBLOCK is ineffective.
static int connect_local(int port, int64_t until)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int flags = fcntl(fd, F_GETFL, 0), error = 0;
    if (flags >= 0) (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    // fcntl can succeed without taking effect on PS5. Require nonblocking ioctl
    // so connect itself cannot exceed the deadline before poll gets control.
    int nonblock = 1;
    if (ioctl(fd, FIONBIO, &nonblock) != 0 || socket_timeout(fd, until) != 0) goto fail;
    struct sockaddr_in to = {0};
#ifndef __linux__
    to.sin_len = sizeof to;
#endif
    to.sin_family = AF_INET;
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    to.sin_port = htons((uint16_t)port);
    if (connect(fd, (struct sockaddr *)&to, sizeof to) != 0) {
        error = errno;
        if (error != EINPROGRESS && error != EWOULDBLOCK && error != EINTR) goto fail;
        for (;;) {
            int64_t left = until - now_ms();
            struct pollfd p = {.fd = fd, .events = POLLOUT};
            if (left <= 0) { error = ETIMEDOUT; goto fail; }
            int rc = poll(&p, 1, (int)left);
            if (rc < 0 && errno == EINTR) continue;
            if (rc <= 0) { error = rc == 0 ? ETIMEDOUT : errno; goto fail; }
            socklen_t size = sizeof error;
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) != 0) error = errno;
            if (error) goto fail;
            break;
        }
    }
    return fd;
fail:
    if (!error) error = errno;
    close(fd);
    errno = error;
    return error == ECONNREFUSED ? -2 : -1;
}

static int io_ready(int fd, short events, int64_t until)
{
    for (;;) {
        int64_t left = until - now_ms();
        if (left <= 0) return -1;
        struct pollfd p = {.fd = fd, .events = events};
        int rc = poll(&p, 1, (int)left);
        if (rc < 0 && errno == EINTR) continue;
        return rc > 0 && !(p.revents & POLLNVAL) ? 0 : -1;
    }
}

static int send_all(int fd, const void *data, size_t size, int64_t until)
{
    const char *p = data;
    while (size) {
        if (io_ready(fd, POLLOUT, until) != 0) return -1;
        ssize_t n = send(fd, p, size, MSG_DONTWAIT);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n <= 0) return -1;
        p += n;
        size -= (size_t)n;
    }
    return 0;
}

// Core uses Content-Length and Connection: close. Reject incomplete/oversized
// replies; cJSON must see a whole successful response, never a version substring.
static int http(const char *method, const char *path, const char *key, char *reply, int64_t until)
{
    int fd = connect_local(9041, until);
    if (fd < 0) return -1;
    char req[512];
    int size = snprintf(req, sizeof req,
                        "%s %s HTTP/1.1\r\nHost: 127.0.0.1:9041\r\nX-Discord-Native: 1\r\n"
                        "%s%s%sContent-Length: 0\r\nConnection: close\r\n\r\n",
                        method, path, key ? "X-Core-Key: " : "", key ? key : "", key ? "\r\n" : "");
    int rc = size > 0 && (size_t)size < sizeof req ? send_all(fd, req, (size_t)size, until) : -1;
    size_t used = 0;
    while (!rc && used < HTTP_CAP - 1) {
        if (io_ready(fd, POLLIN, until) != 0) { rc = -1; break; }
        ssize_t n = recv(fd, reply + used, HTTP_CAP - 1 - used, MSG_DONTWAIT);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n < 0) { rc = -1; break; }
        if (!n) break;
        used += (size_t)n;
    }
    close(fd);
    reply[used] = 0;
    int status = 0;
    if (rc || used == HTTP_CAP - 1 || sscanf(reply, "HTTP/%*s %d", &status) != 1) return -1;
    char *body = strstr(reply, "\r\n\r\n");
    if (!body) return -1;
    int have_length = 0;
    size_t length = 0;
    for (char *line = strstr(reply, "\r\n"); line && line < body;) {
        line += 2;
        if (!strncasecmp(line, "Content-Length:", 15)) {
            char *end;
            const char *value = line + 15;
            while (*value == ' ' || *value == '\t') value++;
            if (have_length || !isdigit((unsigned char)*value)) return -1;
            errno = 0;
            unsigned long long n = strtoull(value, &end, 10);
            if (errno || strncmp(end, "\r\n", 2) || n >= HTTP_CAP) return -1;
            length = (size_t)n;
            have_length = 1;
        }
        line = strstr(line, "\r\n");
    }
    if (!have_length || length != used - (size_t)(body + 4 - reply)) return -1;
    return status;
}

static int read_key(const char *path, char key[65])
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    char buf[67];
    size_t n = fread(buf, 1, sizeof buf, f);
    int ok = !ferror(f);
    fclose(f);
    while (n && (buf[n - 1] == '\r' || buf[n - 1] == '\n')) n--;
    if (!ok || n != 64) return -1;
    for (size_t i = 0; i < n; i++) if (!isxdigit((unsigned char)buf[i])) return -1;
    memcpy(key, buf, 64);
    key[64] = 0;
    return 0;
}

static int core_was_running;
static int stop_core(char *reply)
{
    detail("Stopping running core");
    int64_t until = now_ms() + 30000;
    int fd = connect_local(9041, now_ms() + 1000);
    core_was_running = fd != -2;
    if (fd == -2) return 0;
    if (fd < 0) { detail("Cannot determine whether core stopped; installation stopped"); return -1; }
    close(fd);
    char custom[1024] = "";
    FILE *f = fopen("/data/dcord/app-path", "r");
    if (f) {
        if (fgets(custom, sizeof custom, f)) {
            size_t n = strcspn(custom, "\r\n");
            int complete = custom[n] || feof(f);
            custom[n] = 0;
            if (custom[0] != '/' || !complete ||
                n + sizeof "/control.key" > sizeof custom) custom[0] = 0;
            else memcpy(custom + n, "/control.key", sizeof "/control.key");
        }
        fclose(f);
    }
    const char *keys[] = {"/data/dcord/overlay/control.key", INSTALL "/control.key", custom};
    int accepted = 0, last_status = 0;
    for (size_t i = 0; i < sizeof keys / sizeof *keys; i++) {
        char key[65];
        if (read_key(keys[i], key) != 0) continue;
        int status = http("POST", "/api/quit", key, reply, now_ms() + 2000);
        last_status = status;
        detail("Core quit request (%s): HTTP %d", keys[i], status);
        if (status == 200) { accepted = 1; break; }
    }
    if (!accepted) {
        errno = 0;
        if (last_status)
            detail("Last HTTP status %d: quit request rejected or unavailable", last_status);
        else
            detail("No readable control.key found; cannot authenticate core quit request");
        return -1;
    }
    while (now_ms() < until) {
        int64_t probe_until = now_ms() + 500;
        if (probe_until > until) probe_until = until;
        fd = connect_local(9041, probe_until);
        if (fd == -2) return 0;
        if (fd >= 0) close(fd);
        sleep(1);
    }
    errno = 0;
    detail("Core did not stop within 30 seconds; close Dcord and retry. No processes killed");
    return -1;
}

static unsigned next_percent = 25, next_toast_percent = 25;
static void progress(uint64_t done, uint64_t total)
{
    if (!total) return;
    unsigned percent = done >= total ? 100 : (unsigned)((long double)done * 100 / total);
    ui_progress(percent);
    if (next_percent <= 100 && percent >= next_percent) {
        detail("Unpacking: %u%%", percent);
        next_percent = (percent / 25 + 1) * 25;
    }
    while (next_toast_percent <= 75 && percent >= next_toast_percent) {
        report("Installing... %u%%", next_toast_percent);
        next_toast_percent += 25;
    }
}

// Console launches require root-owned 0777 files and directories, independently
// of the payload's inherited umask. Refuse symlinks or other special entries.
static int install_modes(int fd)
{
    struct stat st;
    if (fstat(fd, &st) != 0 || !(S_ISDIR(st.st_mode) || S_ISREG(st.st_mode))) return -1;
#ifdef __PROSPERO__
    if (fchown(fd, 0, 0) != 0) return -1;
#endif
    if (fchmod(fd, 0777) != 0) return -1;
    if (!S_ISDIR(st.st_mode)) return 0;
    int copy = dup(fd);
    DIR *d = copy >= 0 ? fdopendir(copy) : NULL;
    if (!d) { if (copy >= 0) close(copy); return -1; }
    int rc = 0;
    for (;;) {
        errno = 0;
        struct dirent *e = readdir(d);
        if (!e) { if (errno) rc = -1; break; }
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        int child = openat(fd, e->d_name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
        rc = child >= 0 ? install_modes(child) : -1;
        if (child >= 0) close(child);
        if (rc) break;
    }
    closedir(d);
    return rc;
}

static int copy_file(const char *from, const char *to)
{
    int in = open(from, O_RDONLY | O_NOFOLLOW);
    int out = in >= 0 ? open(to, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0777) : -1;
    char buf[16384];
    int rc = out >= 0 ? 0 : -1;
    while (!rc) {
        ssize_t n = read(in, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { rc = -1; break; }
        if (!n) break;
        for (ssize_t off = 0; off < n;) {
            ssize_t w = write(out, buf + off, (size_t)(n - off));
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) { rc = -1; break; }
            off += w;
        }
    }
    if (out >= 0) {
        if (fsync(out) != 0) rc = -1;
        if (close(out) != 0) rc = -1;
    }
    if (in >= 0) close(in);
    return rc;
}

static int refresh_registered(void)
{
    const char *targets[] = {"/user/appmeta/" PKG_TITLE, "/user/app/" PKG_TITLE "/sce_sys"};
    DIR *d = opendir(INSTALL "/sce_sys");
    if (!d) { detail("Cannot read installed metadata"); return -1; }
    int failed = 0;
    for (struct dirent *e; (e = readdir(d));) {
        if (!strcmp(e->d_name, "param.json") || e->d_name[0] == '.') continue;
        char from[512];
        snprintf(from, sizeof from, INSTALL "/sce_sys/%s", e->d_name);
        struct stat st;
        if (FS_CALL(lstat(from, &st)) != 0 || !S_ISREG(st.st_mode)) continue;
        for (size_t i = 0; i < sizeof targets / sizeof *targets; i++) {
            char to[512], tmp[520];
            snprintf(to, sizeof to, "%s/%s", targets[i], e->d_name);
            snprintf(tmp, sizeof tmp, "%s.new", to);
            if (FS_CALL(lstat(to, &st)) != 0 || !S_ISREG(st.st_mode)) continue;
            if (copy_file(from, tmp) != 0 || FS_CALL(rename(tmp, to)) != 0 || sync_dir(targets[i]) != 0) {
                detail("Metadata refresh failed: %s", to);
                unlink(tmp);
                failed = 1;
            }
        }
    }
    closedir(d);
    return failed ? -1 : 0;
}

static enum ui_state register_app(void)
{
    detail("Registering Dcord");
    struct stat st;
    if (FS_CALL(lstat("/user/appmeta/" PKG_TITLE, &st)) == 0) {
        return refresh_registered() == 0 ? UI_DONE : UI_FAILED;
    }
    if (!data_path_absent_error(errno)) { detail("Cannot inspect title registration"); return UI_FAILED; }
#ifdef __PROSPERO__
    void *lib = dlopen("libSceAppInstUtil.sprx", RTLD_NOW);
    int (*initialize)(void) = lib ? (int (*)(void))dlsym(lib, "sceAppInstUtilInitialize") : NULL;
    int (*install)(const char *, const char *, void *) = lib ?
        (int (*)(const char *, const char *, void *))dlsym(lib, "sceAppInstUtilAppInstallTitleDir") : NULL;
    int rc = -1;
    if (initialize && install) {
        rc = initialize();
        detail("sceAppInstUtilInitialize rc=0x%x", (unsigned)rc);
        if (!rc) {
            rc = install(PKG_TITLE, "/data/homebrew/", NULL);
            detail("sceAppInstUtilAppInstallTitleDir rc=0x%x", (unsigned)rc);
        }
    } else {
        detail("AppInstUtil registration unavailable (library or symbols missing)");
    }
    // Sony module may own initialized IPC state; keep it loaded for payload lifetime.
    if (!rc) return UI_DONE;
    if (initialize && install) {
        errno = 0;
        detail("Title registration failed (AppInstUtil rc=0x%x). Refresh your launcher/ShadowMount", (unsigned)rc);
        return UI_FAILED;
    }
#endif
    detail("Launcher/ShadowMount will pick up Dcord from /data/homebrew");
    return UI_SKIPPED;
}

static int deploy_core(void)
{
    detail("Sending installed core to elfldr on port 9021");
    int in = open(INSTALL "/assets/dcord.elf", O_RDONLY | O_NOFOLLOW);
    struct stat st;
    if (in < 0) return -1;
    if (fstat(in, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) { close(in); return -1; }
    int64_t until = now_ms() + 30000;
    int fd = connect_local(9021, until), rc = fd >= 0 ? 0 : -1;
    char buf[32768];
    off_t left = st.st_size;
    while (!rc && left > 0) {
        if (now_ms() >= until) { rc = -1; break; }
        size_t want = left < (off_t)sizeof buf ? (size_t)left : sizeof buf;
        ssize_t n = read(in, buf, want);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0 || send_all(fd, buf, (size_t)n, until) != 0) { rc = -1; break; }
        left -= n;
    }
    if (fd >= 0) { if (!rc) shutdown(fd, SHUT_WR); close(fd); }
    close(in);
    return rc;
}

static int wait_version(const char *version, char *reply)
{
    detail("Waiting for Dcord %s core", version);
    int64_t until = now_ms() + 30000;
    int status = -1;
    while (now_ms() < until) {
        int64_t request_until = now_ms() + 1500;
        if (request_until > until) request_until = until;
        status = http("GET", "/api/state", NULL, reply, request_until);
        if (status == 200) {
            char *body = strstr(reply, "\r\n\r\n");
            cJSON *json = body ? cJSON_ParseWithOpts(body + 4, NULL, 1) : NULL;
            const cJSON *v = cJSON_GetObjectItemCaseSensitive(json, "version");
            int match = cJSON_IsString(v) && !strcmp(v->valuestring, version);
            cJSON_Delete(json);
            if (match) return 0;
        }
        sleep(1);
    }
    errno = 0;
    detail("Last HTTP status %d: core version did not match %s within 30 seconds", status, version);
    return -1;
}

// A normal install takes about a minute and every wait above is bounded; this only ends a
// run stuck somewhere unbounded (a USB read that never returns), so the payload always exits.
#define WATCHDOG_SECONDS (20 * 60)
static void *watchdog(void *arg)
{
    (void)arg;
    sleep(WATCHDOG_SECONDS);
    static const char line[] = "Dcord installer: watchdog: no finish after 20 minutes, giving up\n";
    if (log_file) { fputs(line, log_file); fflush(log_file); }
#ifdef __PROSPERO__
    klog_printf("%s", line);
#endif
    _exit(2);
    return NULL;
}

int main(void)
{
#ifdef __PROSPERO__
    // elfldr names every payload "payload.elf"; payload managers list names ending in .elf,
    // 19 characters at most (as the core's "dcord-core.elf").
    sceKernelSetProcessName("dcord-installer.elf");
#endif
    signal(SIGPIPE, SIG_IGN);
    pthread_t watchdog_thread;
    if (pthread_create(&watchdog_thread, NULL, watchdog, NULL) == 0)
        pthread_detach(watchdog_thread);
    int guard = -1, new_guard = -1, had_old = 0, swapped = 0, result = 1;
    char zip[1024], why[256] = "", version[64];
    char *reply = NULL;
    enum ui_step active_step = UI_FIND;
    char headline[512] = "", cause[768] = "";
    int failure_saved = 0;
    enum { OTHER, NO_ZIP, MANY_ZIPS, INVALID_ZIP, APP_OPEN, CORE_STOP, CORE_START } failure = OTHER;
    const char *reason = "could not prepare installation";
    int rollback_failed = 0, rolled_back = 0, kept_files = 0, core_stopped = 0;
    if (directory("/data/homebrew") || directory(STATE_DIR)) {
        detail("Cannot create installer log directory: rc=0xffffffff errno=%d (%s)", errno, strerror(errno));
        report("Install failed: could not create installer log folder. Nothing was changed.");
        return 1;
    }
    log_file = FS_CALL(fopen(LOG_PATH, "a"));
    if (!log_file) {
        detail("Cannot open " LOG_PATH ": rc=0x0 errno=%d (%s)", errno, strerror(errno));
        report("Install failed: could not open installer log. Nothing was changed.");
        return 1;
    }
    errno = 0;
    detail("Starting USB installer");
    int ui_rc = ui_start(), ui_error = errno;
    page_started = ui_rc == 0;
    if (!page_started) {
        detail("ui_start: rc=0x%08x errno=%d (%s)", (unsigned)ui_rc, ui_error, strerror(ui_error));
        if (ui_error == EADDRINUSE) {
            open_browser(1);
            fclose(log_file);
            return 0;
        }
        reason = "could not start progress server";
        goto done;
    }
    open_browser(0);
    if (browser_mode) message(3, "follow the progress in the browser");
    ui_step(UI_FIND, UI_RUNNING, NULL);
    detail("Finding Dcord package on USB");
    errno = 0;
    if (pkg_find(zip, sizeof zip, why, sizeof why) != 0) {
        detail("%s", why);
        if (!strcmp(why, "No Dcord zip in the root of a USB drive")) failure = NO_ZIP;
        else if (!strcmp(why, "Several Dcord zips on USB: keep one")) failure = MANY_ZIPS;
        else reason = "could not find package";
        goto done;
    }
    const char *name = strrchr(zip, '/');
    report("Found %s on USB", name ? name + 1 : zip);
    ui_step(UI_FIND, UI_DONE, name ? name + 1 : zip);
    active_step = UI_APP;
    ui_step(UI_APP, UI_RUNNING, NULL);
    if (close_app() != 0) {
        if (app_stayed_open) failure = APP_OPEN;
        else reason = "could not check whether Dcord is closed";
        goto done;
    }
    ui_step(UI_APP, UI_DONE, NULL);
    active_step = UI_CORE;
    ui_step(UI_CORE, UI_RUNNING, NULL);
    reply = malloc(HTTP_CAP);
    if (!reply) { detail("Out of memory"); reason = "out of memory"; goto done; }
    if (stop_core(reply) != 0) { failure = CORE_STOP; goto done; }
    core_stopped |= core_was_running;
    ui_step(UI_CORE, core_stopped ? UI_DONE : UI_SKIPPED,
            core_stopped ? NULL : "No core running");
    active_step = UI_UNPACK;
    ui_step(UI_UNPACK, UI_RUNNING, NULL);
    struct stat st;
    if (FS_CALL(lstat(OLD, &st)) == 0 || !data_path_absent_error(errno)) {
        detail("Previous backup exists or is inaccessible: " OLD "; preserve it and resolve before retrying");
        reason = "previous backup needs attention";
        goto done;
    }
    if (FS_CALL(lstat(INSTALL, &st)) == 0) {
        if (!S_ISDIR(st.st_mode)) { errno = 0; detail("Install path is not a real directory"); reason = "install folder is not usable"; goto done; }
        if (lock_app(INSTALL, &guard) != 0) { detail("Dcord files are busy; close Dcord and retry"); reason = "Dcord files are busy"; goto done; }
        had_old = 1;
    } else if (!data_path_absent_error(errno)) { detail("Cannot inspect existing install"); reason = "could not check installed files"; goto done; }
    detail("Preparing staging directory");
    if (remove_tree(STAGE) != 0) { detail("Cannot safely remove stale staging directory"); reason = "could not clear temporary files"; goto done; }
    detail("Unpacking USB package");
    errno = 0;
    if (pkg_unpack(zip, STAGE, version, sizeof version, progress, why, sizeof why) != 0) {
        detail("%s", why);
        if (!strcasecmp(why, "out of memory")) reason = "out of memory";
        else if (!strcmp(why, "cannot write") || strstr(why, "staging") ||
                 strstr(why, "Staging")) reason = "could not write temporary files";
        else if (!strcmp(why, "Zip file missing or not a regular file")) reason = "could not read USB zip";
        else if (!strncmp(why, "Cannot read ", 12)) reason = "could not read package files";
        else failure = INVALID_ZIP;
        goto done;
    }
    int staged = open(STAGE "/" PKG_TITLE, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    int modes = staged >= 0 ? install_modes(staged) : -1;
    if (staged >= 0) close(staged);
    if (modes != 0) { detail("Cannot prepare staged app permissions"); reason = "could not prepare app permissions"; goto done; }
    // Lock staged inode before publishing it: no unlocked new INSTALL window.
    if (lock_app(STAGE "/" PKG_TITLE, &new_guard) != 0) {
        detail("Staged app files are busy; retry installation"); reason = "temporary app files are busy"; goto done;
    }
    ui_progress(100);
    ui_step(UI_UNPACK, UI_DONE, NULL);
    active_step = UI_CORE;
    ui_step(UI_CORE, UI_RUNNING, "Checking core again before replacing files");
    if (stop_core(reply) != 0) { failure = CORE_STOP; goto done; }
    core_stopped |= core_was_running;
    ui_step(UI_CORE, core_stopped ? UI_DONE : UI_SKIPPED,
            core_stopped ? NULL : "No core running");
    active_step = UI_APP;
    int running = app_running();
    if (running != 0) {
        if (running > 0) errno = 0;
        detail("Dcord opened during installation or its sandbox could not be checked; close it and retry");
        failure = APP_OPEN;
        goto done;
    }
    active_step = UI_SWAP;
    ui_step(UI_SWAP, UI_RUNNING, had_old ? NULL : "No old install to back up");
    detail("Swapping installed app");
    if (had_old && FS_CALL(rename(INSTALL, OLD)) != 0) { detail("Cannot move existing install to backup"); reason = "could not back up installed files"; goto done; }
    if (FS_CALL(rename(STAGE "/" PKG_TITLE, INSTALL)) != 0) {
        detail("Cannot move staged app into place");
        snprintf(cause, sizeof cause, "%s", last_cause);
        failure_saved = 1;
        reason = "could not put app files in place";
        if (had_old && FS_CALL(rename(OLD, INSTALL)) != 0) {
            detail("Rollback failed; previous install preserved at " OLD);
            rollback_failed = 1;
        } else if (had_old) rolled_back = 1;
        if (sync_dir("/data/homebrew") != 0) detail("Cannot sync paths after failed swap");
        goto done;
    }
    swapped = 1;
    if (sync_dir("/data/homebrew") != 0) { detail("Cannot sync installed directory"); reason = "could not save installed files"; goto rollback; }
    ui_step(UI_SWAP, UI_DONE, had_old ? NULL : "No old install to back up");
    active_step = UI_START;
    ui_step(UI_START, UI_RUNNING, NULL);
    // Refusal immediately before upload plus a complete upload proves the old
    // listener cannot satisfy same-version verification. Never deploy over it.
    int probe = connect_local(9041, now_ms() + 1000);
    if (probe >= 0) close(probe);
    if (probe != -2) { if (probe >= 0) errno = 0; detail("Core appeared before upload"); reason = "Dcord started before installation finished"; goto rollback; }
    report("Starting Dcord %s", version);
    if (deploy_core() != 0) { detail("Core upload failed or timed out"); failure = CORE_START; goto rollback; }
    if (wait_version(version, reply) != 0) {
        failure = CORE_START;
        goto rollback;
    }
    ui_step(UI_START, UI_DONE, NULL);
    active_step = UI_REGISTER;
    ui_step(UI_REGISTER, UI_RUNNING, NULL);
    enum ui_state registration = register_app();
    ui_step(UI_REGISTER, registration, registration == UI_DONE ? NULL : last_cause);
    active_step = UI_CLEANUP;
    ui_step(UI_CLEANUP, UI_RUNNING, NULL);
    detail("Cleaning completed installation");
    // Release apps blocked on the old inode before considering removal. A mounted
    // app (including a just-unblocked one) must keep its entire old tree.
    if (guard >= 0) { close(guard); guard = -1; }
    if (sync_dir("/data/homebrew") != 0) {
        detail("Installed; could not sync directory before cleanup");
        ui_step(UI_CLEANUP, UI_FAILED, last_cause);
        kept_files = 1;
    } else if (app_running() != 0) {
        detail("Installed; backup retained until Dcord is closed and cleanup is safe");
        ui_step(UI_CLEANUP, UI_SKIPPED, last_cause);
        kept_files = 1;
    } else if (remove_tree(OLD) || remove_tree(STAGE)) {
        detail("Installed; some backup/staging files retained");
        ui_step(UI_CLEANUP, UI_FAILED, last_cause);
        kept_files = 1;
    } else ui_step(UI_CLEANUP, UI_DONE, NULL);
    if (kept_files) {
        detail("Dcord %s installed. Open Dcord from the home screen.", version);
        snprintf(headline, sizeof headline, "Dcord %s installed. Old files will be cleaned up next time.", version);
    } else snprintf(headline, sizeof headline, "Dcord %s installed. Open Dcord from the home screen.", version);
    result = 0;
    goto done;
rollback:
    snprintf(cause, sizeof cause, "%s", last_cause);
    failure_saved = 1;
    detail("Rolling back installation");
    rollback_failed = 1;
    // Do not move files under a core or app that may have started during launch.
    if (stop_core(reply) != 0 || app_running() != 0) {
        detail("Rollback blocked by running app/core; files preserved. Close Dcord before recovery");
        goto done;
    }
    if (FS_CALL(rename(INSTALL, STAGE "/" PKG_TITLE)) != 0) {
        detail("Cannot move failed install; files preserved for recovery");
        goto done;
    }
    swapped = 0;
    if (had_old && FS_CALL(rename(OLD, INSTALL)) != 0) {
        detail("Rollback failed; previous install at " OLD ", failed install at " STAGE);
        goto done;
    }
    if (sync_dir("/data/homebrew") != 0) detail("Rollback restored paths; directory sync failed");
    detail("Installation rolled back; staging preserved for inspection");
    rollback_failed = 0;
    rolled_back = 1;
done:
    if (result && !failure_saved) snprintf(cause, sizeof cause, "%s", last_cause);
    if (result && swapped) detail("Installation incomplete; install retained%s", had_old ? "; backup at " OLD : "");
    if (result) {
        if (rollback_failed)
            snprintf(headline, sizeof headline, "Install failed and could not be undone automatically. See " LOG_PATH);
        else if (rolled_back && failure == CORE_START)
            snprintf(headline, sizeof headline, "Dcord didn't start. %s", had_old ? "Your previous version was restored." : "Nothing was installed.");
        else if (rolled_back)
            snprintf(headline, sizeof headline, "Install failed: %s. %s", reason, had_old ? "Your previous version was restored." : "Nothing was installed.");
        else if (failure == NO_ZIP)
            snprintf(headline, sizeof headline, "No Dcord zip found in the root of your USB drive.");
        else if (failure == MANY_ZIPS)
            snprintf(headline, sizeof headline, "More than one Dcord zip on USB. Keep only one.");
        else if (failure == INVALID_ZIP)
            snprintf(headline, sizeof headline, "That zip isn't a Dcord package. Nothing was changed.");
        else if (failure == APP_OPEN)
            snprintf(headline, sizeof headline, "Dcord is still open. Close it and run the installer again.");
        else if (failure == CORE_STOP)
            snprintf(headline, sizeof headline, "Couldn't stop the running Dcord. Use Quit in the app, then retry.");
        else
            snprintf(headline, sizeof headline, "Install failed: %s. Nothing was changed.", reason);
    }
    if (result && page_started) {
        char step_failure[1400];
        snprintf(step_failure, sizeof step_failure, "%s %s.", headline, cause);
        ui_step(active_step, UI_FAILED, step_failure);
    }
    // Release the app-folder locks before the result page waits: the app takes a blocking
    // shared lock at startup (app/src/main.cpp), so holding them kept Dcord on its splash
    // screen until the installer exited (console test 2026-12-10).
    if (guard >= 0) { close(guard); guard = -1; }
    if (new_guard >= 0) { close(new_guard); new_guard = -1; }
    if (page_started)
        ui_finish(!result, headline, result ? "See " LOG_PATH " before retrying." :
                  "Open Dcord from the home screen. Log: " LOG_PATH);
    message(result ? 3 : 4, "%s", headline);
    if (browser_mode) ui_wait_closed(120000);
    free(reply);
    fclose(log_file);
    return result;
}
