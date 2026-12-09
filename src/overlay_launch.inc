// SPDX-License-Identifier: AGPL-3.0-or-later
static uint64_t launched_at;
static int reloading, launching, reload_result;
static pthread_mutex_t launch_mu = PTHREAD_MUTEX_INITIALIZER;

static int launch_state(uint64_t *at)
{
    pthread_mutex_lock(&launch_mu);
    const int busy = reloading;
    if (at)
        *at = launched_at;
    pthread_mutex_unlock(&launch_mu);
    return busy;
}
static int launch_reload_result(void)
{
    pthread_mutex_lock(&launch_mu);
    const int result = reload_result;
    reload_result = 0;
    pthread_mutex_unlock(&launch_mu);
    return result;
}

// A payload from the app's assets to elfldr. Returns 1 when every byte was sent, 0 otherwise.
static int send_elf(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return 0;
    const size_t cap = 1 << 20;
    char *elf = malloc(cap);
    if (!elf) {
        fclose(f);
        return 0;
    }
    const size_t n = fread(elf, 1, cap, f);
    const int valid = !ferror(f) && n > 0 && n < cap;
    fclose(f);
    // Local elfldr may be busy during ShellUI restart; one bounded upload budget.
    const uint64_t deadline = mono_ms() + 10000;
    const int fd = valid ? socket(AF_INET, SOCK_STREAM, 0) : -1;
    size_t sent = 0;
    if (fd >= 0) {
        struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(9021)};
#ifdef __PROSPERO__
        to.sin_len = sizeof to;
#endif
        to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        // PS5 may ignore O_NONBLOCK; keep socket admission best-effort.
        const int flags = fcntl(fd, F_GETFL, 0);
        if (flags >= 0)
            (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        int rc = connect(fd, (struct sockaddr *)&to, sizeof to);
        if (rc == 0 || errno == EINPROGRESS) {
            while (sent < n && mono_ms() < deadline) {
                struct pollfd p = {.fd = fd, .events = POLLOUT};
                const uint64_t now = mono_ms();
                if (now >= deadline)
                    break;
                rc = poll(&p, 1, (int)(deadline - now));
                if (rc < 0 && errno == EINTR)
                    continue;
                if (mono_ms() >= deadline || rc <= 0 || (p.revents & (POLLERR | POLLHUP | POLLNVAL)))
                    break;
                int error = 0;
                socklen_t len = sizeof error;
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) || error)
                    break;
                const ssize_t w = send(fd, elf + sent, n - sent, MSG_NOSIGNAL | MSG_DONTWAIT);
                if (w > 0)
                    sent += (size_t)w;
                else if (w == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
                    break;
            }
        }
        close(fd);
    }
    free(elf);
    LOG("overlay: sent %s to elfldr (%zu of %zu bytes)", path, sent, n);
    return valid && sent == n;
}

// The overlay service (overlay/, built into the app), when Settings have it on. A second
// launch exits by itself (its lock). The engine loads once per system UI instance: after
// a core restart it may need overlay_reload().
static int launch_upload(void)
{
    if (!launch_assets_ready()) return 0;
    const int ok = send_elf(app_asset("dcord-overlay.elf"));
    if (ok) {
        pthread_mutex_lock(&launch_mu);
        launched_at = mono_ms();
        pthread_mutex_unlock(&launch_mu);
    }
    return ok;
}

// Admission never waits behind an upload or a reload on the feed thread.
static int launch(void)
{
    pthread_mutex_lock(&launch_mu);
    if (reloading || launching || legacy_running()) {
        pthread_mutex_unlock(&launch_mu);
        return 0;
    }
    launching = 1;
    pthread_mutex_unlock(&launch_mu);
    const int ok = launch_upload();
    pthread_mutex_lock(&launch_mu);
    launching = 0;
    pthread_mutex_unlock(&launch_mu);
    return ok;
}

static void *reload_thread(void *arg)
{
    (void)arg;
    if (running() && !legacy_running()) {
        stop_service();
        for (int i = 0; i < 60 && running(); i++)
            usleep(200000);
    }
    if (!send_elf(app_asset("dcord-overlay-restart.elf"))) {
        LOG("overlay: reload failed, restart payload not uploaded");
        pthread_mutex_lock(&launch_mu);
        launched_at = 0;
        reload_result = -1;
        reloading = 0;
        pthread_mutex_unlock(&launch_mu);
        return NULL;
    }
    sleep(30); // the home screen comes back
    if (!launch_upload()) {
        LOG("overlay: reload failed, service payload not uploaded");
        pthread_mutex_lock(&launch_mu);
        launched_at = 0;
        reload_result = -1;
        reloading = 0;
        pthread_mutex_unlock(&launch_mu);
        return NULL;
    }
    for (int i = 0; i < 100 && (!running() || legacy_running()); i++)
        usleep(200000);
    const int ready = running() && !legacy_running();
    if (ready)
        LOG("overlay: reload confirmed running");
    else
        LOG("overlay: reload timed out waiting for worker");
    pthread_mutex_lock(&launch_mu);
    if (!ready)
        launched_at = 0;
    reload_result = ready ? 1 : -1;
    reloading = 0;
    pthread_mutex_unlock(&launch_mu);
    return NULL;
}

int overlay_reload(void)
{
    pthread_mutex_lock(&launch_mu);
    if (reloading || launching || prefs_get("overlay") != 1) {
        pthread_mutex_unlock(&launch_mu);
        return -1;
    }
    reload_result = 0;
    reloading = 1;
    pthread_mutex_unlock(&launch_mu);
    pthread_t t;
    if (pthread_create(&t, NULL, reload_thread, NULL) != 0) {
        pthread_mutex_lock(&launch_mu);
        reload_result = -1;
        reloading = 0;
        pthread_mutex_unlock(&launch_mu);
        return -1;
    }
    pthread_detach(t);
    return 0;
}

