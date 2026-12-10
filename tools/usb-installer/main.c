// SPDX-License-Identifier: AGPL-3.0-or-later
// Built with -std=gnu11 (see Makefile): the PS5 headers need the BSD names visible.
#include "pkg.h"
#include "../../src/update_guard.h"
#include "../../src/data_path_errors.h"

#include <arpa/inet.h>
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

#define INSTALL "/data/homebrew/" PKG_TITLE
#define STAGE "/data/homebrew/." PKG_TITLE ".install"
#define OLD "/data/homebrew/." PKG_TITLE ".old"
#define STATE_DIR "/data/homebrew/.dcord-installer"
#define LOG_PATH STATE_DIR "/installer.log"
#define FS_CALL(call) (errno = 0, (call))
#define HTTP_CAP (256 * 1024)

static FILE *log_file;

static void message(int toast, const char *fmt, ...)
{
    char message[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(message, sizeof message, fmt, ap);
    va_end(ap);
    fprintf(stderr, "Dcord installer: %s\n", message);
    if (log_file) {
        fprintf(log_file, "%lld Dcord installer: %s\n", (long long)time(NULL), message);
        fflush(log_file);
    }
#ifdef __PROSPERO__
    if (!toast) return;
    struct notification { char reserved[45]; char message[3075]; } req = {0};
    extern int sceKernelSendNotificationRequest(int, struct notification *, size_t, int);
    snprintf(req.message, sizeof req.message, "Dcord installer: %.180s", message);
    sceKernelSendNotificationRequest(0, &req, sizeof req, 0);
#else
    (void)toast;
#endif
}

#define report(...) message(1, __VA_ARGS__)
#define detail(...) message(0, __VA_ARGS__)

static int directory(const char *path)
{
    struct stat st;
    if (FS_CALL(mkdir(path, 0777)) != 0 && errno != EEXIST) return -1;
    return FS_CALL(lstat(path, &st)) == 0 && S_ISDIR(st.st_mode) ? 0 : -1;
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
    return *guard < 0 && (errno == EWOULDBLOCK || errno == EAGAIN) ? -1 : 0;
}

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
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
    closedir(d);
    return running;
}

static int wait_app(void)
{
    report("Checking whether Dcord is closed");
    int64_t until = now_ms() + 120000, closed_since = 0;
    int told = 0;
    while (now_ms() < until) {
        int running = app_running();
        if (running < 0) { report("Cannot check Dcord sandbox; installation stopped"); return -1; }
        if (!running) {
            if (!closed_since) closed_since = now_ms();
            if (now_ms() - closed_since >= 3000) return 0;
        } else {
            closed_since = 0;
            if (!told) { report("Close the Dcord app to continue"); told = 1; }
        }
        sleep(1);
    }
    report("Dcord is still open after 2 minutes; installation stopped");
    return -1;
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
    close(fd);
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

static int stop_core(char *reply)
{
    report("Stopping running core");
    int64_t until = now_ms() + 30000;
    int fd = connect_local(9041, now_ms() + 1000);
    if (fd == -2) return 0;
    if (fd < 0) { report("Cannot determine whether core stopped; installation stopped"); return -1; }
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
    int accepted = 0;
    for (size_t i = 0; i < sizeof keys / sizeof *keys; i++) {
        char key[65];
        if (read_key(keys[i], key) != 0) continue;
        int status = http("POST", "/api/quit", key, reply, now_ms() + 2000);
        detail("Core quit request (%s): HTTP %d", keys[i], status);
        if (status == 200) { accepted = 1; break; }
    }
    if (!accepted) {
        report("Cannot stop core: quit keys missing or rejected; close Dcord/core and retry");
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
    report("Core did not stop within 30 seconds; close Dcord and retry. No processes killed");
    return -1;
}

static unsigned next_percent = 25;
static void progress(uint64_t done, uint64_t total)
{
    if (!total) return;
    unsigned percent = done >= total ? 100 : (unsigned)((long double)done * 100 / total);
    if (next_percent <= 100 && percent >= next_percent) {
        report("Unpacking: %u%%", percent);
        next_percent = (percent / 25 + 1) * 25;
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

static void refresh_registered(void)
{
    const char *targets[] = {"/user/appmeta/" PKG_TITLE, "/user/app/" PKG_TITLE "/sce_sys"};
    DIR *d = opendir(INSTALL "/sce_sys");
    if (!d) { report("Cannot read installed metadata"); return; }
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
                unlink(tmp);
                report("Metadata refresh failed: %s", to);
            }
        }
    }
    closedir(d);
}

static void register_app(void)
{
    report("Registering Dcord");
    struct stat st;
    if (FS_CALL(lstat("/user/appmeta/" PKG_TITLE, &st)) == 0) {
        refresh_registered();
        return;
    }
    if (!data_path_absent_error(errno)) { report("Cannot inspect title registration"); return; }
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
        report("AppInstUtil registration unavailable (library or symbols missing)");
    }
    // Sony module may own initialized IPC state; keep it loaded for payload lifetime.
    if (!rc) return;
#endif
    report("Launcher/ShadowMount will pick up Dcord from /data/homebrew");
}

static int deploy_core(void)
{
    report("Sending installed core to elfldr on port 9021");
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
    report("Waiting for Dcord %s core", version);
    int64_t until = now_ms() + 30000;
    while (now_ms() < until) {
        int64_t request_until = now_ms() + 1500;
        if (request_until > until) request_until = until;
        if (http("GET", "/api/state", NULL, reply, request_until) == 200) {
            char *body = strstr(reply, "\r\n\r\n");
            cJSON *json = body ? cJSON_ParseWithOpts(body + 4, NULL, 1) : NULL;
            const cJSON *v = cJSON_GetObjectItemCaseSensitive(json, "version");
            int match = cJSON_IsString(v) && !strcmp(v->valuestring, version);
            cJSON_Delete(json);
            if (match) return 0;
        }
        sleep(1);
    }
    return -1;
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    int lock = -1, guard = -1, new_guard = -1, had_old = 0, swapped = 0, result = 1;
    char zip[1024], why[256] = "", version[64];
    char *reply = NULL;
    if (directory("/data/homebrew") || directory(STATE_DIR)) {
        report("Cannot create installer log directory");
        return 1;
    }
    log_file = fopen(LOG_PATH, "a");
    if (!log_file) { report("Cannot open " LOG_PATH); return 1; }
    // Keep lock inode in place: unlinking it allows another process to lock a
    // different inode while an existing installer still holds the original.
    lock = open(STATE_DIR "/.lock", O_RDWR | O_CREAT | O_NOFOLLOW, 0600);
    if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB) != 0) {
        report("Another installer is running, or installer lock unavailable");
        goto done;
    }
    report("Finding Dcord package on USB");
    if (pkg_find(zip, sizeof zip, why, sizeof why) != 0) { report("%s", why); goto done; }
    if (wait_app() != 0) goto done;
    reply = malloc(HTTP_CAP);
    if (!reply) { report("Out of memory"); goto done; }
    if (stop_core(reply) != 0) goto done;
    struct stat st;
    if (FS_CALL(lstat(OLD, &st)) == 0 || !data_path_absent_error(errno)) {
        report("Previous backup exists or is inaccessible: " OLD "; preserve it and resolve before retrying");
        goto done;
    }
    if (FS_CALL(lstat(INSTALL, &st)) == 0) {
        if (!S_ISDIR(st.st_mode)) { report("Install path is not a real directory"); goto done; }
        if (lock_app(INSTALL, &guard) != 0) { report("Dcord files are busy; close Dcord and retry"); goto done; }
        had_old = 1;
    } else if (!data_path_absent_error(errno)) { report("Cannot inspect existing install"); goto done; }
    report("Preparing staging directory");
    if (remove_tree(STAGE) != 0) { report("Cannot safely remove stale staging directory"); goto done; }
    report("Unpacking USB package");
    if (pkg_unpack(zip, STAGE, version, sizeof version, progress, why, sizeof why) != 0) {
        report("%s", why);
        goto done;
    }
    int staged = open(STAGE "/" PKG_TITLE, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    int modes = staged >= 0 ? install_modes(staged) : -1;
    if (staged >= 0) close(staged);
    if (modes != 0) { report("Cannot prepare staged app permissions"); goto done; }
    // Lock staged inode before publishing it: no unlocked new INSTALL window.
    if (lock_app(STAGE "/" PKG_TITLE, &new_guard) != 0) {
        report("Staged app files are busy; retry installation"); goto done;
    }
    if (stop_core(reply) != 0) goto done;
    if (app_running() != 0) { report("Dcord opened during installation; close it and retry"); goto done; }
    report("Swapping installed app");
    if (had_old && FS_CALL(rename(INSTALL, OLD)) != 0) { report("Cannot move existing install to backup"); goto done; }
    if (FS_CALL(rename(STAGE "/" PKG_TITLE, INSTALL)) != 0) {
        report("Cannot move staged app into place");
        if (had_old && FS_CALL(rename(OLD, INSTALL)) != 0) report("Rollback failed; previous install preserved at " OLD);
        if (sync_dir("/data/homebrew") != 0) detail("Cannot sync paths after failed swap");
        goto done;
    }
    swapped = 1;
    if (sync_dir("/data/homebrew") != 0) { detail("Cannot sync installed directory"); goto rollback; }
    // Refusal immediately before upload plus a complete upload proves the old
    // listener cannot satisfy same-version verification. Never deploy over it.
    int probe = connect_local(9041, now_ms() + 1000);
    if (probe >= 0) close(probe);
    if (probe != -2) { detail("Core appeared before upload"); goto rollback; }
    if (deploy_core() != 0) { detail("Core upload failed or timed out"); goto rollback; }
    if (wait_version(version, reply) != 0) {
        detail("Core version did not match %s within 30 seconds", version);
        goto rollback;
    }
    register_app();
    report("Cleaning completed installation");
    // Release apps blocked on the old inode before considering removal. A mounted
    // app (including a just-unblocked one) must keep its entire old tree.
    if (guard >= 0) { close(guard); guard = -1; }
    if (sync_dir("/data/homebrew") != 0 || app_running() != 0) {
        report("Installed; backup retained until Dcord is closed and cleanup is safe");
    } else if (remove_tree(OLD) || remove_tree(STAGE)) {
        report("Installed; some backup/staging files retained");
    }
    report("Dcord %s installed. Open Dcord from the home screen.", version);
    result = 0;
    goto done;
rollback:
    report("Rolling back installation");
    // Do not move files under a core or app that may have started during launch.
    if (stop_core(reply) != 0 || app_running() != 0) {
        report("Rollback blocked by running app/core; files preserved. Close Dcord before recovery");
        goto done;
    }
    if (FS_CALL(rename(INSTALL, STAGE "/" PKG_TITLE)) != 0) {
        report("Cannot move failed install; files preserved for recovery");
        goto done;
    }
    swapped = 0;
    if (had_old && FS_CALL(rename(OLD, INSTALL)) != 0) {
        report("Rollback failed; previous install at " OLD ", failed install at " STAGE);
        goto done;
    }
    if (sync_dir("/data/homebrew") != 0) report("Rollback restored paths; directory sync failed");
    report("Installation rolled back; staging preserved for inspection");
done:
    if (result && swapped) detail("Installation incomplete; install retained%s", had_old ? "; backup at " OLD : "");
    free(reply);
    if (guard >= 0) close(guard);
    if (new_guard >= 0) close(new_guard);
    if (lock >= 0) close(lock);
    fclose(log_file);
    return result;
}
