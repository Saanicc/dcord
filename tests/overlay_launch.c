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
static const char *app_asset(const char *name)
{
    static _Thread_local char p[256];
    snprintf(p, sizeof p, "%s/%s", APP_ASSETS, name);
    return p;
}
#define LOG(...) ((void)0)
static int assets_ready;
static int launch_assets_ready(void) { return assets_ready; }
static _Thread_local uint64_t ticks;
static _Thread_local int socket_id;
static uint64_t mono_ms(void) { return ticks; }
static int fake_running_value, fake_running_ready_after, fake_running_calls;
static int running(void)
{
    ++fake_running_calls;
    if (fake_running_ready_after > 0 && fake_running_calls >= fake_running_ready_after)
        return 1;
    return fake_running_value;
}
static int fake_legacy;
static int legacy_running(void) { return fake_legacy; }
static int stop_calls;
static void stop_service(void) { ++stop_calls; fake_running_value = 0; }
static int prefs_get(const char *key) { (void)key; return 1; }
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static int next_fd, paused, resume_first, stalled, create_fail, creates, fcntl_fail_cmd;
static unsigned char streams[2][64];
static size_t lengths[2], send_limit;
static unsigned busy_ms, writable_delay_ms, sleep_calls, usleep_calls;
static void *(*reload_job)(void *);
static char fake_assets_dir[128];

static FILE *fake_fopen(const char *path, const char *mode)
{
    const size_t prefix = strlen(APP_ASSETS);
    if (fake_assets_dir[0] && strncmp(path, APP_ASSETS, prefix) == 0 && path[prefix] == '/') {
        char mapped[256];
        if (snprintf(mapped, sizeof mapped, "%s%s", fake_assets_dir, path + prefix) >= (int)sizeof mapped)
            return NULL;
        return fopen(mapped, mode);
    }
    return fopen(path, mode);
}
static unsigned fake_sleep(unsigned sec)
{
    ++sleep_calls;
    ticks += (uint64_t)sec * 1000;
    return 0;
}
static int fake_usleep(useconds_t usec)
{
    ++usleep_calls;
    ticks += (uint64_t)(usec / 1000);
    return 0;
}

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
    if (cmd == fcntl_fail_cmd) {
        errno = EINVAL;
        return -1;
    }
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
#define fopen fake_fopen
#define sleep fake_sleep
#define usleep fake_usleep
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
#undef fopen
#undef sleep
#undef usleep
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
    assert(!launch_upload() && next_fd == 0); // No upload before the artwork worker's first attempt.
    assets_ready = 1;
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
    assert(launch_reload_result() == -1 && launch_reload_result() == 0);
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

    // PS5 cannot rely on O_NONBLOCK taking effect: neither fcntl failure rejects upload.
    const int failed_commands[] = {F_GETFL, F_SETFL};
    for (size_t i = 0; i < sizeof failed_commands / sizeof *failed_commands; i++) {
        fcntl_fail_cmd = failed_commands[i];
        next_fd = 0; lengths[0] = 0; ticks = 0;
        assert(send_elf(path_a) == 1 && lengths[0] == 8);
    }
    fcntl_fail_cmd = -1;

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
    assert(send_elf(path_a) == 0);
    assert(ticks == 10000 && lengths[0] == 6);
    assert(!memcmp(streams[0], "AAAAAA", 6));

    // The same short writes finish when every writable delay is 1 ms shorter.
    next_fd = 0;
    lengths[0] = 0;
    writable_delay_ms = 2499;
    ticks = 0;
    assert(send_elf(path_a) == 1);
    assert(ticks == 9996 && lengths[0] == 8);
    assert(!memcmp(streams[0], "AAAAAAAA", 8));

    send_limit = 0;
    writable_delay_ms = 0;
    stalled = 1;
    ticks = 0;
    assert(send_elf(path_a) == 0);
    assert(ticks == 10000); // Permanently unwritable socket consumes one deadline.
    stalled = 0;

    // Legacy locks require reload; never upload a second, incompatible service.
    fake_legacy = 1;
    unsigned before_sockets = next_fd;
    assert(launch() == 0 && next_fd == (int)before_sockets);
    fake_legacy = 0;

    // R8-17: launch() returns upload outcome and only stamps launched_at on full upload.
    char assets_tmpl[] = "/tmp/overlay-launch-assets-XXXXXX";
    assert(mkdtemp(assets_tmpl));
    snprintf(fake_assets_dir, sizeof fake_assets_dir, "%s", assets_tmpl);
    char svc_elf[256], rst_elf[256];
    assert(snprintf(svc_elf, sizeof svc_elf, "%s/dcord-overlay.elf", fake_assets_dir) < (int)sizeof svc_elf);
    assert(snprintf(rst_elf, sizeof rst_elf, "%s/dcord-overlay-restart.elf", fake_assets_dir) < (int)sizeof rst_elf);
    launched_at = 0;
    ticks = 5000;
    assert(launch() == 0); // missing asset fails, does not stamp launched_at
    uint64_t stamped = 99;
    assert(!launch_state(&stamped) && stamped == 0);
    FILE *fs = fopen(svc_elf, "wb");
    assert(fs && fwrite("SERVICE1", 1, 8, fs) == 8 && fclose(fs) == 0);
    stalled = 1;
    next_fd = 0; lengths[0] = 0;
    assert(launch() == 0); // stalled upload fails, does not stamp launched_at
    assert(!launch_state(&stamped) && stamped == 0);
    stalled = 0;
    next_fd = 0; lengths[0] = 0;
    ticks = 7777;
    assert(launch() == 1); // complete upload succeeds and stamps launched_at
    assert(!launch_state(&stamped) && stamped == 7777);

    // R8-19: reload_thread fails fast when restart payload fails, without sleeping 30 s.
    sleep_calls = usleep_calls = 0;
    reloading = 1;
    launched_at = 7777;
    next_fd = 0; lengths[0] = 0;
    reload_job(NULL);
    assert(!launch_state(&stamped) && stamped == 0 && sleep_calls == 0);
    assert(launch_reload_result() == -1 && launch_reload_result() == 0);

    // R8-19: reload_thread fails cleanly when service upload fails after restart.
    FILE *fr = fopen(rst_elf, "wb");
    assert(fr && fwrite("RESTART1", 1, 8, fr) == 8 && fclose(fr) == 0);
    assert(remove(svc_elf) == 0);
    sleep_calls = usleep_calls = 0;
    reloading = 1;
    launched_at = 7777;
    next_fd = 0; lengths[0] = 0; lengths[1] = 0;
    reload_job(NULL);
    assert(!launch_state(&stamped) && stamped == 0 && sleep_calls == 1);
    assert(launch_reload_result() == -1);

    // R8-19: reload_thread waits for running() confirmation; timeout clears launched_at.
    fs = fopen(svc_elf, "wb");
    assert(fs && fwrite("SERVICE1", 1, 8, fs) == 8 && fclose(fs) == 0);
    fake_running_value = 0; fake_running_ready_after = 0; fake_running_calls = 0;
    sleep_calls = usleep_calls = 0;
    reloading = 1;
    next_fd = 0; lengths[0] = 0; lengths[1] = 0;
    reload_job(NULL);
    assert(!launch_state(&stamped) && stamped == 0 && usleep_calls == 100);
    assert(launch_reload_result() == -1);

    // R8-19: reload_thread preserves launched_at when worker confirms running() within budget.
    fake_running_value = 0; fake_running_ready_after = 4; fake_running_calls = 0;
    sleep_calls = usleep_calls = 0;
    reloading = 1;
    next_fd = 0; lengths[0] = 0; lengths[1] = 0;
    ticks = 12000;
    reload_job(NULL);
    assert(!launch_state(&stamped) && stamped > 0 && usleep_calls < 100);
    assert(launch_reload_result() == 1);

    // A fresh-looking current status must not confirm reload while legacy locks remain.
    fake_legacy = 1; fake_running_value = 1; fake_running_ready_after = 0;
    unsigned before_stops = stop_calls;
    usleep_calls = 0; reloading = 1;
    next_fd = 0; lengths[0] = lengths[1] = 0;
    reload_job(NULL);
    assert(!launch_state(&stamped) && stamped == 0 && usleep_calls == 100);
    assert(launch_reload_result() == -1);
    assert(stop_calls == (int)before_stops);
    fake_legacy = 0;

    unlink(svc_elf); unlink(rst_elf); rmdir(fake_assets_dir);
    unlink(path_a); unlink(path_b);
    pthread_barrier_destroy(&gate);
    return 0;
}
