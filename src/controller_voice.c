// SPDX-License-Identifier: AGPL-3.0-or-later
// Core manages call lifetime and saved preference; supervised worker owns USB.
#include "controller_voice.h"
#include "prefs.h"
#include "voice.h"
#include "voice_audio.h"

#include <stdatomic.h>

static atomic_int paused, suppressed, owned, state, plugged;
enum { OFF, STARTING, ON, MISSING, STOPPING, ERROR };
#ifdef __PROSPERO__
static int worker_busy(void);
#endif

void cv_set_tv(int tv)
{
    (void)prefs_set("controller_audio", !tv);
}

int cv_tv(void)
{
    return !cv_usb_audio_enabled() || !prefs_get("controller_audio");
}

int cv_holds_controller(void)
{
    if (!cv_usb_audio_enabled()) return 0;
#ifdef __PROSPERO__
    return owned || worker_busy();
#else
    return owned;
#endif
}

int cv_available(void)
{
    return cv_usb_audio_enabled() && (plugged || vau_usb_connected() || vau_remote_play_reserved());
}

void cv_pause(int on)
{
    paused = on;
    vau_usb_pause(on);
}

void cv_stop(void)
{
    suppressed = 1;
}

const char *cv_state(void)
{
    if (!cv_usb_audio_enabled()) return "off";
    if (vau_remote_play_reserved())
        return "remote_play";
    if (vau_usb_connected())
        return "on";
    static const char *const names[] = {"off", "starting", "on", "missing", "stopping", "error"};
    return names[atomic_load(&state)];
}

#ifndef __PROSPERO__
void cv_init(void)
{
}
int cv_shutdown(unsigned timeout_ms)
{
    (void)timeout_ms;
    return 0;
}
#else
#include "ds5_usb.h"
#include "ds5_usb_owner.h"
#include "log.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define WORKER "/data/homebrew/PPSA99072/assets/controller-audio.elf"
#define WORKER_LOCK "/data/dcord/vpad-probe.lock"
#define WORKER_MAX_BYTES (16u * 1024u * 1024u)

static atomic_int shutdown_requested;
static pthread_t supervisor;
static pthread_mutex_t supervisor_mutex = PTHREAD_MUTEX_INITIALIZER;
static int supervisor_started, supervisor_exited;

static uint64_t milliseconds(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static int worker_busy(void)
{
    // Includes handback/recovery after the worker's PCM socket has closed.
    if (ds5_usb_owner_busy(DS5_USB_OWNER_DIR))
        return 1;
    int fd = open(WORKER_LOCK, O_RDWR);
    if (fd < 0)
        return errno == ENOENT ? 0 : 1;
    int busy = flock(fd, LOCK_EX | LOCK_NB) != 0;
    close(fd);
    return busy;
}

enum { LAUNCH_OK = 0, LAUNCH_PARTIAL = -1, LAUNCH_UNSENT = -2 };

static int launch_worker(void)
{
    if (atomic_load(&shutdown_requested))
        return LAUNCH_UNSENT;
    int worker_fd = open(WORKER, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (worker_fd < 0) {
        LOG("controller audio: worker asset unavailable (%d)", errno);
        return LAUNCH_UNSENT;
    }
    struct stat info;
    if (fstat(worker_fd, &info) || !S_ISREG(info.st_mode) || info.st_size <= 0 ||
        (uint64_t)info.st_size > WORKER_MAX_BYTES) {
        close(worker_fd);
        LOG("controller audio: invalid worker asset size");
        return LAUNCH_UNSENT;
    }
    FILE *file = fdopen(worker_fd, "rb");
    if (!file) {
        close(worker_fd);
        return LAUNCH_UNSENT;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0), result = LAUNCH_UNSENT;
    if (fd < 0)
        goto done;
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0)
        goto done;
    struct sockaddr_in to = {.sin_len = sizeof to, .sin_family = AF_INET, .sin_port = htons(9021)};
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int rc = connect(fd, (struct sockaddr *)&to, sizeof to);
    if (rc != 0 && errno != EINPROGRESS)
        goto done;
    uint64_t now = milliseconds();
    if (!now)
        goto done;
    uint64_t deadline = now + 3000u;
    size_t total = 0;
    unsigned char bytes[4096];
    while (!atomic_load(&shutdown_requested) && !vau_usb_blocked() && !atomic_load(&paused) &&
           !atomic_load(&suppressed) && (now = milliseconds()) && now < deadline) {
        struct pollfd wait = {.fd = fd, .events = POLLOUT};
        rc = poll(&wait, 1, 50);
        if (rc < 0 && errno == EINTR)
            continue;
        if (rc <= 0)
            continue;
        if (wait.revents & (POLLERR | POLLHUP | POLLNVAL))
            goto done;
        int error = 0;
        socklen_t len = sizeof error;
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) != 0 || error)
            goto done;
        size_t n = fread(bytes, 1, sizeof bytes, file);
        if (!n) {
            if (!ferror(file) && total == (size_t)info.st_size)
                result = 0;
            break;
        }
        if (n > WORKER_MAX_BYTES - total || total + n > (size_t)info.st_size)
            goto done;
        for (size_t sent = 0; sent < n;) {
            // Positive short writes also consume the deadline; check every send.
            now = milliseconds();
            if (!now || now >= deadline || atomic_load(&shutdown_requested) || vau_usb_blocked() ||
                atomic_load(&paused) || atomic_load(&suppressed))
                goto done;
            ssize_t count = send(fd, bytes + sent, n - sent, MSG_NOSIGNAL);
            if (count > 0) {
                result = LAUNCH_PARTIAL; // A delayed worker may exist after any bytes escape.
                sent += (size_t)count;
                total += (size_t)count;
            } else if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                if (!milliseconds() || milliseconds() >= deadline || atomic_load(&shutdown_requested) || vau_usb_blocked() || atomic_load(&paused) || atomic_load(&suppressed))
                    goto done;
                usleep(1000);
            } else
                goto done;
        }
    }
done:
    if (fd >= 0)
        close(fd);
    fclose(file);
    LOG("controller audio: worker launch %s", result == 0 ? "sent" : "failed");
    return result;
}

static void *supervise(void *unused)
{
    (void)unused;
    int stopping = 0, seen_owner = 0;
    uint64_t started = 0, retry = 0, presence_at = 0;
    for (;;) {
        usleep(200000);
        int shutting_down = atomic_load(&shutdown_requested);
        if (shutting_down && !owned)
            break;
        int call = shutting_down ? 0 : voice_wanted();
        if (!call && !shutting_down)
            suppressed = 0;
        int want = cv_worker_wanted(call, prefs_loaded() && vau_controller_wanted(), owned,
            shutting_down || paused || suppressed || vau_usb_blocked());
        uint64_t now = milliseconds();
        // Share cable presence with the pickers; never probe from a UI/feed thread.
        if (!shutting_down && now >= presence_at && !owned && !vau_usb_connected() && !vau_remote_play_reserved() && !worker_busy()) {
            plugged = ds5_usb_present();
            presence_at = now + 1000u;
        }
        if (owned) {
            if (vau_usb_connected())
                seen_owner = 1;
            if (!want && !stopping) {
                stopping = 1;
                state = STOPPING;
                vau_usb_release();
            }
            if (stopping) {
                if (vau_usb_connected())
                    vau_usb_release();
                if ((seen_owner || now - started >= 4000u) && !worker_busy()) {
                    owned = 0;
                    stopping = seen_owner = 0;
                    state = OFF;
                    if (retry < now + 1000u)
                        retry = now + 1000u;
                }
            } else if (vau_usb_connected())
                state = ON;
            else if ((seen_owner || now - started >= 10000u) && !worker_busy()) {
                owned = 0;
                seen_owner = 0;
                state = ERROR;
                retry = now + 10000u;
            }
            continue;
        }
        if (!want) {
            state = OFF;
            continue;
        }
        if (vau_usb_connected()) {
            state = ON;
            continue;
        }
        if (now < retry || worker_busy())
            continue;
        if (!plugged) {
            state = MISSING;
            retry = now + 2000u;
            continue;
        }
        if (atomic_load(&shutdown_requested))
            continue;
        state = STARTING;
        owned = 1;
        started = now;
        int launch_result = launch_worker();
        if (launch_result != LAUNCH_OK) {
            state = ERROR;
            if (launch_result == LAUNCH_UNSENT) {
                // No bytes reached elfldr: there can be no late worker to wait for.
                owned = 0;
                stopping = 0;
            } else
                stopping = 1;
            retry = now + 10000u;
        }
    }
    pthread_mutex_lock(&supervisor_mutex);
    supervisor_exited = 1;
    pthread_mutex_unlock(&supervisor_mutex);
    return NULL;
}

void cv_init(void)
{
    // parked: enable cv_usb_audio_enabled() to start the USB supervisor again.
    if (!cv_usb_audio_enabled()) return;
    pthread_mutex_lock(&supervisor_mutex);
    if (!supervisor_started && !atomic_load(&shutdown_requested)) {
        if (pthread_create(&supervisor, NULL, supervise, NULL) != 0) {
            state = ERROR;
            LOG("controller audio: supervisor failed to start");
        } else
            supervisor_started = 1;
    }
    pthread_mutex_unlock(&supervisor_mutex);
}

int cv_shutdown(unsigned timeout_ms)
{
    // Terminal admission stop: cv_init cannot restart this supervisor.
    atomic_store(&shutdown_requested, 1);
    atomic_store(&suppressed, 1);
    pthread_mutex_lock(&supervisor_mutex);
    if (!supervisor_started) {
        pthread_mutex_unlock(&supervisor_mutex);
        return 0;
    }
    if (timeout_ms > 30000u)
        timeout_ms = 30000u;
    uint64_t now = milliseconds();
    if (!now) {
        pthread_mutex_unlock(&supervisor_mutex);
        return -1;
    }
    uint64_t deadline = now + timeout_ms;
    // Monotonic polling avoids wall-clock jumps and platform-specific condition
    // clock attributes. The supervisor holds this mutex only for its exit ack.
    while (supervisor_started && !supervisor_exited) {
        pthread_mutex_unlock(&supervisor_mutex);
        now = milliseconds();
        if (!now || now >= deadline) {
            LOG("controller audio: supervisor shutdown not acknowledged");
            return -1;
        }
        uint64_t remaining = deadline - now;
        usleep((useconds_t)(remaining < 10u ? remaining : 10u) * 1000u);
        pthread_mutex_lock(&supervisor_mutex);
    }
    int rc = supervisor_started ? pthread_join(supervisor, NULL) : 0;
    if (!rc)
        supervisor_started = 0;
    pthread_mutex_unlock(&supervisor_mutex);
    return rc ? -1 : 0;
}
#endif
