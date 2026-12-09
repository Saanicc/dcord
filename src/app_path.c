// SPDX-License-Identifier: AGPL-3.0-or-later
#include "app_path.h"
#include "log.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef __PROSPERO__
#include <sys/mount.h>
#endif

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
#ifdef __PROSPERO__
static char folder[APP_PATH_CAP] = "/data/homebrew/PPSA99072";
static int resolved;
static unsigned long long last;
static int attempted;
#else
static char folder[APP_PATH_CAP] = ".";
static int resolved = 1;
#endif

int app_path_mount_match(const char *s)
{
    const char *prefix = "/mnt/sandbox/PPSA99072_";
    if (strncmp(s, prefix, strlen(prefix))) return 0;
    s += strlen(prefix);
    for (int i = 0; i < 3; ++i) {
        if (*s < '0' || *s > '9') return 0;
        ++s;
    }
    return strcmp(s, "/app0") == 0;
}

int app_path_mount_source(const char *source, size_t field_cap, char *out, size_t cap,
                          int (*fn)(const char *, struct stat *))
{
    // A filled mount field can be silently truncated by the kernel.
    size_t n = strnlen(source, field_cap);
    if (field_cap < 2 || n >= field_cap - 1 || n >= cap || source[0] != '/') return 0;
    const char *p = source;
    struct stat st;
    if (!strncmp(p, "/user/data/", 11) && fn(p + 5, &st) == 0) p += 5;
    memcpy(out, p, strlen(p) + 1);
    return 1;
}

// ShadowMount exposes the app at /system_ex/app/<title>, itself a mount of the real folder
// (/data/homebrew/..., a USB folder): follow mounts while their source is a valid app folder.
int app_path_follow(char *path, size_t cap, const char *const *on, const char *const *from, int n,
                    size_t field_cap, int (*fn)(const char *, struct stat *))
{
    int hops = 0;
    for (; hops < 4; ++hops) {
        int i = 0;
        while (i < n && strcmp(on[i], path)) ++i;
        char next[APP_PATH_CAP];
        if (i == n || !app_path_mount_source(from[i], field_cap, next, sizeof next, fn) ||
            !strcmp(next, path) || !app_path_valid(next, fn) || strlen(next) >= cap) break;
        memcpy(path, next, strlen(next) + 1);
    }
    return hops;
}

int app_path_candidate(unsigned i, char *out, size_t cap)
{
    int n;
    if (i == 0) n = snprintf(out, cap, "/data/homebrew/PPSA99072");
    else if (i <= 8) n = snprintf(out, cap, "/mnt/usb%u/homebrew/PPSA99072", i - 1);
    else if (i <= 10) n = snprintf(out, cap, "/mnt/ext%u/homebrew/PPSA99072", i - 9);
    else return 0;
    return n >= 0 && (size_t)n < cap;
}

int app_path_valid(const char *path, int (*fn)(const char *, struct stat *))
{
    struct stat st;
    char child[APP_PATH_CAP];
    size_t n = strlen(path);
    if (!n || n + sizeof "/sce_sys/param.json" > sizeof child ||
        fn(path, &st) || !S_ISDIR(st.st_mode)) return 0;
    snprintf(child, sizeof child, "%s/sce_sys/param.json", path);
    if (fn(child, &st) || !S_ISREG(st.st_mode)) return 0;
    snprintf(child, sizeof child, "%s/assets", path);
    return fn(child, &st) == 0 && S_ISDIR(st.st_mode);
}

#ifdef __PROSPERO__
static int saved_path(char *out)
{
    FILE *f = fopen("/data/dcord/app-path", "r");
    if (!f) return 0;
    int ok = fgets(out, APP_PATH_CAP, f) != NULL;
    if (ok) {
        size_t n = strcspn(out, "\r\n");
        if (!out[n] && !feof(f)) ok = 0;
        if (out[n] == '\r') { if (out[n + 1] != '\n') ok = 0; }
        out[n] = 0;
        if (fgetc(f) != EOF) ok = 0;
    }
    fclose(f);
    return ok && out[0] == '/';
}

#endif

int app_path_refresh(void)
{
#ifdef __PROSPERO__
    pthread_mutex_lock(&mu);
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now)) { pthread_mutex_unlock(&mu); return 0; }
    unsigned long long ms = (unsigned long long)now.tv_sec * 1000 + (unsigned long long)now.tv_nsec / 1000000;
    if (attempted && ms - last < 2000) { pthread_mutex_unlock(&mu); return 0; }
    int first = !attempted;
    attempted = 1;
    last = ms;
    char found[APP_PATH_CAP] = "", saved[APP_PATH_CAP] = "";
    const char *source = "mount";
    unsigned checked = 0;
    int count = getfsstat(NULL, 0, MNT_NOWAIT);
    struct statfs *mounts = count > 0 ? calloc((size_t)count, sizeof *mounts) : NULL;
    if (mounts) {
        int got = getfsstat(mounts, (long)((size_t)count * sizeof *mounts), MNT_NOWAIT);
        for (int i = 0; i < got && i < count; ++i) {
            if (strnlen(mounts[i].f_mntonname, MNAMELEN) >= MNAMELEN - 1 ||
                !app_path_mount_match(mounts[i].f_mntonname)) continue;
            char candidate[APP_PATH_CAP];
            if (!app_path_mount_source(mounts[i].f_mntfromname, MNAMELEN,
                                       candidate, sizeof candidate, stat)) continue;
            ++checked;
            if (app_path_valid(candidate, stat)) { snprintf(found, sizeof found, "%s", candidate); break; }
        }
        if (found[0]) {
            const char **on = calloc((size_t)count, sizeof *on), **from = calloc((size_t)count, sizeof *from);
            int n = 0;
            for (int i = 0; on && from && i < got && i < count; ++i) {
                if (strnlen(mounts[i].f_mntonname, MNAMELEN) >= MNAMELEN - 1) continue;
                on[n] = mounts[i].f_mntonname;
                from[n++] = mounts[i].f_mntfromname;
            }
            if (on && from) app_path_follow(found, sizeof found, on, from, n, MNAMELEN, stat);
            free(on);
            free(from);
        }
        free(mounts);
    }
    int have_saved = saved_path(saved);
    if (!found[0] && have_saved) {
        ++checked;
        if (app_path_valid(saved, stat)) { strcpy(found, saved); source = "saved"; }
    }
    for (unsigned i = 0; !found[0] && i < 11; ++i) {
        char candidate[APP_PATH_CAP];
        app_path_candidate(i, candidate, sizeof candidate);
        ++checked;
        if (app_path_valid(candidate, stat)) { strcpy(found, candidate); source = "search"; }
    }
    int changed = found[0] && (!resolved || strcmp(folder, found));
    if (changed) {
        strcpy(folder, found);
        LOG("app: install folder %s (%s)", folder, source);
    } else if (!found[0] && (resolved || first)) {
        LOG("app: install folder not found yet (checked mount table, saved path, %u locations)", checked);
    }
    resolved = found[0] != 0;
    if (resolved && !strcmp(source, "mount") && (!have_saved || strcmp(saved, found))) {
        FILE *f = fopen("/data/dcord/app-path.new", "w");
        if (f) {
            int ok = fprintf(f, "%s\n", found) > 0;
            if (fclose(f)) ok = 0;
            if (ok) (void)rename("/data/dcord/app-path.new", "/data/dcord/app-path");
        }
    }
    pthread_mutex_unlock(&mu);
    return changed;
#else
    return 0;
#endif
}

int app_path_resolved(void)
{
    pthread_mutex_lock(&mu);
    int result = resolved;
    pthread_mutex_unlock(&mu);
    return result;
}
const char *app_dir(void)
{
    static _Thread_local char snapshot[APP_PATH_CAP];
    pthread_mutex_lock(&mu);
    strcpy(snapshot, folder);
    pthread_mutex_unlock(&mu);
    return snapshot;
}
const char *app_asset(const char *name)
{
    app_path_refresh();
    static _Thread_local char path[APP_PATH_CAP + 256];
    snprintf(path, sizeof path, "%s/assets/%s", app_dir(), name);
    return path;
}

const char *app_file(const char *name)
{
    app_path_refresh();
    static _Thread_local char path[APP_PATH_CAP + 256];
    snprintf(path, sizeof path, "%s/%s", app_dir(), name);
    return path;
}
