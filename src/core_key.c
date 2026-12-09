// SPDX-License-Identifier: AGPL-3.0-or-later
#include "core_key.h"
#include "app_path.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char key[CORE_KEY_LEN + 1];
static char path[APP_PATH_CAP + 32];
static char error[200];
static pthread_mutex_t write_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int ready;

static int key_mode(int fd)
{
    if (fchmod(fd, 0644) == 0) return 0;
    return errno == EINVAL || errno == EOPNOTSUPP || errno == ENOSYS || errno == EPERM ? 0 : -1;
}

// Caller holds write_lock. Never rotate the in-memory boot key on an I/O error.
static int write_key(void)
{
#ifdef __PROSPERO__
    if (!app_path_resolved()) {
        snprintf(error, sizeof error, "install folder not found");
        errno = ENOENT;
        return -1;
    }
#endif
    char tmp[sizeof path + 4];
    snprintf(tmp, sizeof tmp, "%s.new", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    int saved = fd < 0 ? errno : 0;
    if (fd >= 0 && key_mode(fd)) saved = errno;
    size_t sent = 0;
    while (!saved && sent < CORE_KEY_LEN) {
        ssize_t n = write(fd, key + sent, CORE_KEY_LEN - sent);
        if (n > 0) sent += (size_t)n;
        else if (n < 0 && errno == EINTR) continue;
        else saved = n == 0 ? EIO : errno;
    }
    if (fd >= 0 && close(fd) && !saved) saved = errno;
    if (!saved && rename(tmp, path)) saved = errno;
    if (saved) {
        unlink(tmp);
        // Preserve the filename and tail of long install paths, plus a plain reason.
        const size_t len = strlen(path);
        const char *tail = len > 100 ? path + len - 100 : path;
        snprintf(error, sizeof error, "cannot write %s%.100s: %.76s",
                 len > 100 ? "..." : "", tail, strerror(saved));
        errno = saved;
        return -1;
    }
    error[0] = 0;
    return 0;
}

// Runtime consumers do not share the app's mount namespace.
static void mirror_key(void)
{
#ifdef __PROSPERO__
    mkdir("/data/dcord/overlay", 0755);
    const char *target = "/data/dcord/overlay/control.key";
    char bytes[CORE_KEY_LEN + 1];
    FILE *f = fopen(target, "rb");
    size_t n = f ? fread(bytes, 1, sizeof bytes, f) : 0;
    if (f) fclose(f);
    if (n == CORE_KEY_LEN && !memcmp(bytes, key, CORE_KEY_LEN)) return;
    const char *tmp = "/data/dcord/overlay/control.key.new";
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    int ok = fd >= 0 && key_mode(fd) == 0 && write(fd, key, CORE_KEY_LEN) == CORE_KEY_LEN;
    if (fd >= 0 && close(fd)) ok = 0;
    if (ok) (void)rename(tmp, target);
    else unlink(tmp);
#endif
}

int core_key_make(const char *dir, const unsigned char raw[32])
{
    pthread_mutex_lock(&write_lock);
    if (!ready) {
        for (int i = 0; i < 32; i++) snprintf(key + 2 * i, 3, "%02x", raw[i]);
        ready = 1;
    }
    snprintf(path, sizeof path, "%s/control.key", dir);
    int result = write_key();
    int saved = errno;
    mirror_key();
    pthread_mutex_unlock(&write_lock);
    if (result) errno = saved;
    return result;
}

void core_key_keep(void)
{
    app_path_refresh();
    pthread_mutex_lock(&write_lock);
    if (ready) {
#ifdef __PROSPERO__
        if (!app_path_resolved()) {
            snprintf(error, sizeof error, "install folder not found");
            mirror_key();
            pthread_mutex_unlock(&write_lock);
            return;
        }
        char next[sizeof path];
        snprintf(next, sizeof next, "%s/control.key", app_dir());
        int changed = strcmp(next, path) != 0;
        strcpy(path, next);
#else
        int changed = 0;
#endif
        char bytes[CORE_KEY_LEN + 1];
        FILE *f = fopen(path, "rb");
        size_t n = f ? fread(bytes, 1, sizeof bytes, f) : 0;
        int bad = !f || ferror(f);
        if (f) fclose(f);
        int result = 0;
        if (changed || bad || n != CORE_KEY_LEN || memcmp(bytes, key, CORE_KEY_LEN))
            result = write_key();
        else error[0] = 0;
        int saved = errno;
        mirror_key();
        if (result) errno = saved;
    }
    pthread_mutex_unlock(&write_lock);
}

const char *core_key_error(void)
{
    static _Thread_local char snapshot[sizeof error];
    pthread_mutex_lock(&write_lock);
    snprintf(snapshot, sizeof snapshot, "%s", error);
    pthread_mutex_unlock(&write_lock);
    if (!*snapshot && !app_path_resolved())
        snprintf(snapshot, sizeof snapshot, "install folder not found");
    return snapshot;
}

int core_key_ok(const char *s, size_t n)
{
    if (!ready || n != CORE_KEY_LEN) return 0;
    unsigned char d = 0;
    for (size_t i = 0; i < CORE_KEY_LEN; i++) d |= (unsigned char)(s[i] ^ key[i]);
    return d == 0;
}
