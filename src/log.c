// SPDX-License-Identifier: AGPL-3.0-or-later
#include "log.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "status.h"

#ifdef __PROSPERO__
#include <ps5/klog.h>
#endif

static pthread_mutex_t file_lock = PTHREAD_MUTEX_INITIALIZER;
static int file_fd = -1;
static char core_path[512], previous_path[512], logs_dir[400], app_dir[400];
static _Atomic time_t app_seen;
static _Atomic int writer_ready;
static pthread_mutex_t queue_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t queue_wake = PTHREAD_COND_INITIALIZER;
static pthread_cond_t queue_drained = PTHREAD_COND_INITIALIZER;
static char pending[64][512];
static unsigned queue_head, queue_count;
static char audit_pending[64][512];
static unsigned audit_head, audit_count;
static int writer_busy;
static int log_info_wait_ms = 200;
static void file_line(const char *line);

// Keep filesystem failures separate from LOG/the sink: either may already hold
// a logging lock. Some PS5 libc failures provide no errno at all.
#define LOG_FS_CALL(call) (errno = 0, (call))
static void log_io_error(const char *call, const char *path)
{
    int error = errno;
    char line[640];
    if (error)
        snprintf(line, sizeof line, "logs: %s %s (errno %d)", call, path, error);
    else
        snprintf(line, sizeof line, "logs: %s %s (errno unknown)", call, path);
#ifdef __PROSPERO__
    klog_printf("[discord] %s\n", line);
#else
    fprintf(stderr, "[discord] %s\n", line);
#endif
    errno = error;
}

static void *file_loop(void *unused)
{
    (void)unused;
    for (;;) {
        char line[512];
        pthread_mutex_lock(&queue_lock);
        while (!queue_count && !audit_count)
            pthread_cond_wait(&queue_wake, &queue_lock);
        if (audit_count) {
            memcpy(line, audit_pending[audit_head], sizeof line);
            audit_head = (audit_head + 1) % 64;
            audit_count--;
        } else {
            memcpy(line, pending[queue_head], sizeof line);
            queue_head = (queue_head + 1) % 64;
            queue_count--;
        }
        writer_busy = 1;
        pthread_mutex_unlock(&queue_lock);
        file_line(line); // filesystem delays never hold the queue lock or a LOG caller
        pthread_mutex_lock(&queue_lock);
        writer_busy = 0;
        if (!queue_count && !audit_count)
            pthread_cond_broadcast(&queue_drained);
        pthread_mutex_unlock(&queue_lock);
    }
    return NULL;
}

void log_flush(int timeout_ms)
{
    if (!atomic_load(&writer_ready))
        return;
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += timeout_ms / 1000;
    until.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (until.tv_nsec >= 1000000000L) {
        until.tv_sec++;
        until.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&queue_lock);
    while (queue_count > 0 || audit_count > 0 || writer_busy) {
        if (pthread_cond_timedwait(&queue_drained, &queue_lock, &until) != 0)
            break;
    }
    pthread_mutex_unlock(&queue_lock);
}

static void queue_line(const char *line)
{
    if (!atomic_load(&writer_ready) || pthread_mutex_trylock(&queue_lock) != 0)
        return;
    if (queue_count < 64) {
        snprintf(pending[(queue_head + queue_count) % 64], sizeof pending[0], "%s", line);
        queue_count++;
        pthread_cond_signal(&queue_wake);
    }
    pthread_mutex_unlock(&queue_lock);
}

// Copy a snapshot of the tail, never more than LOG_FILE_LIMIT bytes. Atomic replacement
// keeps interrupted copies from exposing partial output or damaging the previous copy.
int log_copy_tail(const char *source, const char *destination)
{
    int in = LOG_FS_CALL(open(source, O_RDONLY | O_NONBLOCK | O_NOFOLLOW));
    struct stat st;
    if (in < 0) {
        if (errno != ENOENT && errno != EPERM) log_io_error("open", source);
        return -1;
    }
    if (LOG_FS_CALL(fstat(in, &st)) != 0) {
        log_io_error("fstat", source);
        close(in);
        return -1;
    }
    if (!S_ISREG(st.st_mode)) {
        close(in);
        return -1;
    }
    char temp[600];
    if (snprintf(temp, sizeof temp, "%s.XXXXXX", destination) >= (int)sizeof temp) {
        close(in);
        return -1;
    }
    int out = LOG_FS_CALL(mkstemp(temp)), ok = out >= 0;
    if (!ok) log_io_error("mkstemp", temp);
    off_t left = st.st_size > LOG_FILE_LIMIT ? LOG_FILE_LIMIT : st.st_size;
    off_t offset = st.st_size - left;
    char buffer[16384];
    while (ok && left > 0) {
        size_t want = left < (off_t)sizeof buffer ? (size_t)left : sizeof buffer;
        ssize_t n = LOG_FS_CALL(pread(in, buffer, want, offset));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) { // source truncated during the copy: try again on the next poll
            if (n < 0) log_io_error("pread", source);
            ok = 0;
            break;
        }
        ssize_t at = 0;
        while (at < n) {
            ssize_t w = LOG_FS_CALL(write(out, buffer + at, (size_t)(n - at)));
            if (w < 0 && errno == EINTR)
                continue;
            if (w <= 0) {
                if (!w) errno = EIO;
                log_io_error("write", temp);
                ok = 0;
                break;
            }
            at += w;
        }
        offset += n;
        left -= n;
    }
    if (LOG_FS_CALL(close(in)) != 0) {
        log_io_error("close", source);
        ok = 0;
    }
    if (out >= 0 && LOG_FS_CALL(close(out)) != 0) {
        log_io_error("close", temp);
        ok = 0;
    }
    if (ok) {
        if (LOG_FS_CALL(rename(temp, destination)) == 0) return 0;
        log_io_error("rename", destination);
    }
    if (out >= 0 && LOG_FS_CALL(unlink(temp)) != 0 && errno != ENOENT && errno != EPERM)
        log_io_error("unlink", temp);
    return -1;
}

typedef struct { int valid; struct stat info; } copy_stamp;
static copy_stamp copied[2]; // only the copying thread uses these after log_init

static void copy_app_logs(void)
{
    const char *names[] = {"app.log", "app.prev.log"};
    for (int i = 0; i < 2; i++) {
        char source[512], destination[512];
        struct stat st;
        snprintf(source, sizeof source, "%s/%s", app_dir, names[i]);
        snprintf(destination, sizeof destination, "%s/%s", logs_dir, names[i]);
        if (LOG_FS_CALL(stat(source, &st)) != 0) {
            if (errno != ENOENT && errno != EPERM) log_io_error("stat", source);
            continue;
        }
        const struct stat *was = &copied[i].info;
        if (copied[i].valid && was->st_dev == st.st_dev && was->st_ino == st.st_ino &&
            was->st_size == st.st_size && was->st_mtim.tv_sec == st.st_mtim.tv_sec &&
            was->st_mtim.tv_nsec == st.st_mtim.tv_nsec)
            continue;
        if (log_copy_tail(source, destination) == 0)
            copied[i].info = st, copied[i].valid = 1;
    }
}

void log_app_activity(void)
{
    atomic_store(&app_seen, time(NULL)); // no disk I/O on a request thread
}

static void *copy_loop(void *unused)
{
    (void)unused;
    int connected = 0;
    time_t last = time(NULL);
    for (;;) {
        sleep(1);
        time_t now = time(NULL), seen = atomic_load(&app_seen);
        int active = seen && now - seen <= 8;
        if (active != connected || now < last || now - last >= 60) {
            copy_app_logs();
            connected = active;
            last = now;
        }
    }
    return NULL;
}

int log_init(const char *directory, const char *app_source)
{
    // Called once at startup, before other threads log. NULL source disables copying
    // for standalone host runs/tests, which have no console sandbox.
    if (snprintf(logs_dir, sizeof logs_dir, "%s", directory) >= (int)sizeof logs_dir)
        return -1;
    if (LOG_FS_CALL(mkdir(directory, 0700)) != 0 && errno != EEXIST) {
        log_io_error("mkdir", directory);
        return -1;
    }
    snprintf(core_path, sizeof core_path, "%s/core.log", logs_dir);
    snprintf(previous_path, sizeof previous_path, "%s/core.prev.log", logs_dir);
    file_fd = LOG_FS_CALL(open(core_path, O_WRONLY | O_CREAT | O_APPEND | O_NONBLOCK | O_NOFOLLOW, 0600));
    if (file_fd < 0) log_io_error("open", core_path);
    pthread_t writer;
    pthread_attr_t writer_attr;
    // Explicit stack: the default for a payload thread may be as small as 64 KiB.
    int file_ok = pthread_attr_init(&writer_attr) == 0;
    if (file_ok) {
        pthread_attr_setstacksize(&writer_attr, 256 * 1024);
        file_ok = pthread_create(&writer, &writer_attr, file_loop, NULL) == 0;
        pthread_attr_destroy(&writer_attr);
    }
    if (file_ok) {
        pthread_detach(writer);
        atomic_store(&writer_ready, 1);
    }
    if (app_source) {
        if (snprintf(app_dir, sizeof app_dir, "%s", app_source) >= (int)sizeof app_dir)
            return -1;
        copy_app_logs();
        pthread_t thread;
        pthread_attr_t attr;
        if (pthread_attr_init(&attr) != 0)
            return -1;
        int r = pthread_attr_setstacksize(&attr, 128 * 1024);
        if (!r)
            r = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (!r)
            r = pthread_create(&thread, &attr, copy_loop, NULL);
        pthread_attr_destroy(&attr);
        if (r)
            return -1;
    }
    return file_ok ? 0 : -1;
}

static int64_t log_mono_ms(void);
static void file_line_locked(const char *line)
{
    static int64_t next_open_ms;
    if (file_fd < 0 && core_path[0] && log_mono_ms() >= next_open_ms) {
        next_open_ms = log_mono_ms() + 5000; // a missing directory must not double every klog line
        file_fd = LOG_FS_CALL(open(core_path, O_WRONLY | O_CREAT | O_APPEND | O_NONBLOCK | O_NOFOLLOW, 0600));
        if (file_fd < 0) log_io_error("open", core_path);
    }
    if (file_fd >= 0) {
        char output[544];
        int n = snprintf(output, sizeof output, "[discord] %s\n", line);
        struct stat st;
        int ok = LOG_FS_CALL(fstat(file_fd, &st)) == 0;
        if (!ok) log_io_error("fstat", core_path);
        else ok = S_ISREG(st.st_mode);
        if (ok && st.st_size + n > LOG_FILE_LIMIT) {
            ok = LOG_FS_CALL(rename(core_path, previous_path)) == 0;
            if (!ok) log_io_error("rename", core_path);
            if (ok) {
                int old_fd = file_fd;
                file_fd = -1;
                if (LOG_FS_CALL(close(old_fd)) != 0) {
                    log_io_error("close", previous_path);
                    return;
                }
                file_fd = LOG_FS_CALL(open(core_path, O_WRONLY | O_CREAT | O_APPEND | O_NONBLOCK | O_NOFOLLOW, 0600));
                if (file_fd < 0) log_io_error("open", core_path);
            }
        }
        if (ok && file_fd >= 0) {
            size_t at = 0;
            while (at < (size_t)n) {
                ssize_t w = LOG_FS_CALL(write(file_fd, output + at, (size_t)n - at));
                if (w < 0 && errno == EINTR)
                    continue;
                if (w <= 0) {
                    if (!w) errno = EIO;
                    log_io_error("write", core_path);
                    break;
                }
                at += (size_t)w;
            }
        }
    }
}

static void file_line(const char *line)
{
    if (pthread_mutex_trylock(&file_lock) != 0)
        return;
    file_line_locked(line);
    pthread_mutex_unlock(&file_lock);
}

static int64_t log_mono_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

void log_info_printf(const char *fmt, ...)
{
    char line[512] = "INFO ";
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line + 5, sizeof line - 5, fmt, ap);
    va_end(ap);
#ifdef __PROSPERO__
    klog_printf("[discord] %s\n", line);
#else
    fprintf(stderr, "[discord] %s\n", line);
#endif
    // Reserve audit capacity separately from ordinary LOG traffic. Waiting covers
    // queue admission only; all storage work belongs to the existing writer.
    const int64_t deadline = log_mono_ms() + log_info_wait_ms;
    while (atomic_load(&writer_ready)) {
        int queued = 0;
        if (pthread_mutex_trylock(&queue_lock) == 0) {
            if (audit_count < 64) {
                snprintf(audit_pending[(audit_head + audit_count) % 64], sizeof audit_pending[0], "%s", line);
                audit_count++;
                pthread_cond_signal(&queue_wake);
                queued = 1;
            }
            pthread_mutex_unlock(&queue_lock);
        }
        if (queued || log_mono_ms() >= deadline)
            break;
        usleep(5000);
    }
    status_log(line);
}

void log_printf(const char *fmt, ...)
{
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
#ifdef __PROSPERO__
    klog_printf("[discord] %s\n", line);
#else
    fprintf(stderr, "[discord] %s\n", line);
#endif
    queue_line(line);
    status_log(line);
}
