// SPDX-License-Identifier: AGPL-3.0-or-later
// Exercise the parked console supervisor on the host. No network or device I/O.
#include <assert.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "../src/controller_voice.h"
#include "../src/prefs.h"
#include "../src/voice.h"
#include "../src/voice_audio.h"
#include "../src/log.h"
#include "ds5_usb.h"
#include "ds5_usb_owner.h"

// Only the console's sockaddr initializer needs a host ABI substitute. All
// socket creation is stubbed below, so this structure never enters the kernel.
struct test_sockaddr_in {
    uint8_t sin_len;
    sa_family_t sin_family;
    in_port_t sin_port;
    struct in_addr sin_addr;
};
static int test_open(const char *, int, ...);
static int test_socket(int, int, int);
static int test_clock_gettime(clockid_t, struct timespec *);
static int test_usleep(useconds_t);
static int test_join(pthread_t, void **);
// The install folder resolver is tested in tests/app_path.c; here only the asset name matters.
static const char *app_asset(const char *name)
{
    static char path[256];
    snprintf(path, sizeof path, "/app/assets/%s", name);
    return path;
}
#define __PROSPERO__ 1
#define sockaddr_in test_sockaddr_in
#define open test_open
#define socket test_socket
#define clock_gettime test_clock_gettime
#define usleep test_usleep
#define pthread_join test_join
#include "../src/controller_voice.c"
#undef __PROSPERO__
#undef sockaddr_in
#undef open
#undef socket
#undef clock_gettime
#undef usleep
#undef pthread_join

static uint64_t test_ms = 1000;
static int clock_error, clock_calls, cancel_launch, acknowledge_wait, joins, sleeps, worker_opens;
static char worker_path[512];
static int test_open(const char *path, int flags, ...)
{
    if (!strcmp(path, WORKER_LOCK)) { errno = ENOENT; return -1; }
    assert(!strcmp(path, "/app/assets/controller-audio.elf"));
    assert((flags & (O_NONBLOCK | O_NOFOLLOW)) == (O_NONBLOCK | O_NOFOLLOW));
    ++worker_opens;
    if (cancel_launch) {
        atomic_store(&shutdown_requested, 1); // Cancellation races admission before any send.
        errno = ENOENT;
        return -1;
    }
    assert(worker_path[0]);
    return open(worker_path, flags);
}
static int test_socket(int family, int type, int protocol)
{
    assert(family == AF_INET && type == SOCK_STREAM && protocol == 0);
    errno = ECONNREFUSED;
    return -1; // Never create a real socket.
}
static int test_clock_gettime(clockid_t clock_id, struct timespec *ts)
{
    assert(clock_id == CLOCK_MONOTONIC);
    ++clock_calls;
    if (clock_error) return -1;
    ts->tv_sec = (time_t)(test_ms / 1000);
    ts->tv_nsec = (long)(test_ms % 1000) * 1000000;
    return 0;
}
static int test_usleep(useconds_t delay)
{
    assert(++sleeps < 1000);
    test_ms += delay / 1000;
    if (acknowledge_wait) supervisor_exited = 1;
    return 0;
}
static int test_join(pthread_t thread, void **result)
{
    (void)thread; (void)result; ++joins; return 0;
}
int prefs_get(const char *key) { (void)key; return 0; }
int prefs_set(const char *key, int value) { (void)key; (void)value; return 0; }
int prefs_loaded(void) { return 1; }
int voice_wanted(void) { return 1; }
int vau_controller_wanted(void) { return 1; }
int vau_usb_blocked(void) { return 0; }
int vau_usb_connected(void) { return 0; }
int vau_remote_play_reserved(void) { return 0; }
void vau_usb_pause(int on) { (void)on; }
void vau_usb_release(void) {}
int ds5_usb_present(void) { return 1; }
int ds5_usb_owner_busy(const char *directory) { (void)directory; return 0; }
void log_printf(const char *format, ...) { (void)format; }

int main(void)
{
    assert(!cv_usb_audio_enabled());
    cv_init();
    assert(!supervisor_started);
    clock_error = 1;
    assert(cv_shutdown(3000) == 0 && clock_calls == 0 && joins == 0);
    clock_error = 0;
    owned = 1;
    assert(!cv_holds_controller());
    owned = 0;
    assert(!cv_holds_controller());

    atomic_store(&shutdown_requested, 0);
    suppressed = 0;
    cancel_launch = 1;
    uint64_t before = test_ms;
    assert(supervise(NULL) == NULL);
    assert(worker_opens == 1 && supervisor_exited && !owned);
    assert(test_ms - before <= 400); // No four-second grace period for an unsent launch.
    cancel_launch = 0;

    supervisor_started = 1; supervisor_exited = 0;
    acknowledge_wait = 1;
    assert(cv_shutdown(3000) == 0 && joins == 1 && !supervisor_started);
    acknowledge_wait = 0;
    supervisor_started = 1; supervisor_exited = 0;
    before = test_ms;
    assert(cv_shutdown(20) == -1 && test_ms - before == 20 && joins == 1);
    supervisor_started = 0; // No real supervisor thread was created by this test.

    char directory[] = "/tmp/controller-worker-XXXXXX";
    assert(mkdtemp(directory));
    snprintf(worker_path, sizeof worker_path, "%s/worker", directory);
    atomic_store(&shutdown_requested, 0);
    assert(mkfifo(worker_path, 0600) == 0);
    alarm(2);
    assert(launch_worker() == LAUNCH_UNSENT);
    alarm(0);
    assert(unlink(worker_path) == 0);
    char target[512];
    snprintf(target, sizeof target, "%s/asset", directory);
    int fd = open(target, O_CREAT | O_EXCL | O_WRONLY, 0600);
    assert(fd >= 0 && write(fd, "ELF", 3) == 3 && close(fd) == 0);
    assert(symlink(target, worker_path) == 0);
    assert(launch_worker() == LAUNCH_UNSENT); // O_NOFOLLOW rejects without opening the target.
    assert(unlink(worker_path) == 0 && rename(target, worker_path) == 0);
    assert(launch_worker() == LAUNCH_UNSENT); // Fake socket refuses; no bytes can escape.
    assert(unlink(worker_path) == 0 && rmdir(directory) == 0);
    return 0;
}
