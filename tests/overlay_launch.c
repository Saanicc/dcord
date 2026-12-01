// SPDX-License-Identifier: AGPL-3.0-or-later
// Production launch/reload admission and upload, with deterministic socket seams.
#include <assert.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define APP_ASSETS "/nonexistent-overlay-test"
#define LOG(...) ((void)0)
static _Thread_local uint64_t ticks;
static _Thread_local int socket_id;
static uint64_t mono_ms(void) { return ticks; }
static int running(void) { return 0; }
static void stop_service(void) {}
static int prefs_get(const char *key) { (void)key; return 1; }
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static int next_fd, paused, resume_first, stalled, create_fail, creates;
static unsigned char streams[2][64];
static size_t lengths[2], send_limit;
static unsigned busy_ms, writable_delay_ms;
static void *(*reload_job)(void *);

static int fake_socket(int domain, int type, int protocol)
{
    assert(domain == AF_INET && type == SOCK_STREAM && protocol == 0);
    pthread_mutex_lock(&mu);
    socket_id = next_fd++;
    pthread_mutex_unlock(&mu);
    return socket_id + 100;
}
static int fake_fcntl(int fd, int cmd, ...)
{
    (void)fd;
    assert(cmd == F_GETFL || cmd == F_SETFL);
    return 0;
}
static int fake_connect(int fd, const struct sockaddr *to, socklen_t len)
{
    (void)fd; (void)to; (void)len;
    errno = EINPROGRESS;
    return -1;
}
static int fake_poll(struct pollfd *p, nfds_t n, int timeout)
{
    assert(n == 1 && timeout > 0 && timeout <= 10000);
    if (stalled) {
        ticks += (unsigned)timeout;
        return 0;
    }
    const unsigned delay = busy_ms ? busy_ms : writable_delay_ms;
    busy_ms = 0;
    if (delay >= (unsigned)timeout) {
        ticks += (unsigned)timeout;
        return 0;
    }
    ticks += delay;
    p->revents = POLLOUT;
    return 1;
}
static int fake_getsockopt(int fd, int level, int opt, void *value, socklen_t *len)
{
    (void)fd; (void)len;
    assert(level == SOL_SOCKET && opt == SO_ERROR);
    *(int *)value = 0;
    return 0;
}
static ssize_t fake_send(int fd, const void *bytes, size_t len, int flags)
{
    (void)flags;
    const int id = fd - 100;
    assert(id >= 0 && id < 2 && len <= sizeof streams[id]);
    if (send_limit && len > send_limit)
        len = send_limit;
    pthread_mutex_lock(&mu);
    if (id == 0) {
        paused = 1;
        pthread_cond_broadcast(&cv);
        while (!resume_first)
            pthread_cond_wait(&cv, &mu);
    }
    assert(lengths[id] + len <= sizeof streams[id]);
    memcpy(streams[id] + lengths[id], bytes, len);
    lengths[id] += len;
    pthread_mutex_unlock(&mu);
    return (ssize_t)len;
}
static int fake_close(int fd) { (void)fd; return 0; }
static int fake_create(pthread_t *t, const pthread_attr_t *attr, void *(*fn)(void *), void *arg)
{
    (void)attr; (void)arg;
    if (create_fail) return EAGAIN;
    ++creates;
    reload_job = fn;
    *t = pthread_self();
    return 0;
}
static int fake_detach(pthread_t t) { (void)t; return 0; }
#define socket fake_socket
#define fcntl fake_fcntl
#define connect fake_connect
#define poll fake_poll
#define getsockopt fake_getsockopt
#define send fake_send
#define close fake_close
#define pthread_create fake_create
#define pthread_detach fake_detach
#include "../src/overlay_launch.inc"
#undef pthread_create
#undef pthread_detach
#undef close

static pthread_barrier_t gate;
static void *reload_caller(void *arg)
{
    pthread_barrier_wait(&gate);
    *(int *)arg = overlay_reload();
    return NULL;
}
static void *upload(void *arg) { send_elf(arg); return NULL; }

int main(void)
{
    pthread_t a, b;
    int ra, rb;
    pthread_barrier_init(&gate, NULL, 2);
    assert(!pthread_create(&a, NULL, reload_caller, &ra));
    assert(!pthread_create(&b, NULL, reload_caller, &rb));
    pthread_join(a, NULL); pthread_join(b, NULL);
    assert((ra == 0) != (rb == 0));
    assert(creates == 1 && reload_job && launch_state(NULL));
    launch(); // Startup cannot enter during reload.
    assert(next_fd == 0);
    reloading = 0; // No worker runs in this seam.
    create_fail = 1;
    assert(overlay_reload() == -1 && !launch_state(NULL));
    create_fail = 0;
    launching = 1;
    assert(overlay_reload() == -1);
    launching = 0;

    char path_a[] = "/tmp/overlay-launch-a-XXXXXX", path_b[] = "/tmp/overlay-launch-b-XXXXXX";
    int fa = mkstemp(path_a), fb = mkstemp(path_b);
    assert(fa >= 0 && fb >= 0);
    assert(write(fa, "AAAAAAAA", 8) == 8 && write(fb, "BBBBBBBB", 8) == 8);
    close(fa); close(fb);
    assert(!pthread_create(&a, NULL, upload, path_a));
    pthread_mutex_lock(&mu);
    while (!paused) pthread_cond_wait(&cv, &mu);
    pthread_mutex_unlock(&mu);
    assert(!pthread_create(&b, NULL, upload, path_b));
    pthread_join(b, NULL);
    pthread_mutex_lock(&mu);
    resume_first = 1;
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
    pthread_join(a, NULL);
    assert(lengths[0] == 8 && lengths[1] == 8);
    assert(!memcmp(streams[0], "AAAAAAAA", 8) && !memcmp(streams[1], "BBBBBBBB", 8));

    // Busy but healthy elfldr can take 5 s before accepting writes.
    next_fd = 0;
    lengths[0] = 0;
    busy_ms = 5000;
    ticks = 0;
    send_elf(path_a);
    assert(ticks == 5000 && lengths[0] == 8);

    // Progress must not reset the shared deadline: the fourth write is too late.
    next_fd = 0;
    lengths[0] = 0;
    send_limit = 2;
    writable_delay_ms = 2500;
    ticks = 0;
    send_elf(path_a);
    assert(ticks == 10000 && lengths[0] == 6);
    assert(!memcmp(streams[0], "AAAAAA", 6));

    // The same short writes finish when every writable delay is 1 ms shorter.
    next_fd = 0;
    lengths[0] = 0;
    writable_delay_ms = 2499;
    ticks = 0;
    send_elf(path_a);
    assert(ticks == 9996 && lengths[0] == 8);
    assert(!memcmp(streams[0], "AAAAAAAA", 8));

    send_limit = 0;
    writable_delay_ms = 0;
    stalled = 1;
    ticks = 0;
    send_elf(path_a);
    assert(ticks == 10000); // Permanently unwritable socket consumes one deadline.
    unlink(path_a); unlink(path_b);
    pthread_barrier_destroy(&gate);
    return 0;
}
