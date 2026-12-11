// SPDX-License-Identifier: AGPL-3.0-or-later
#include "prefs.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "log.h"

typedef struct {
    const char *key;
    int min, max, def;
    int value;
} pref;

static pref prefs[] = {
    {"golive_quality", 0, 3, 0, 0}, // broadcast.h bc_profile: 720p30, 720p60, 1080p30, 1080p60
    {"golive_method", 0, 1, 0, 0}, // 0 hardware encoder (default), 1 Remote Play (dummy fallback)
    {"golive_h265", 0, 1, 0, 0}, // experimental SDR HEVC, hardware encoder on FW13
    {"golive_rp_hevc", 0, 1, 1, 1}, // Remote Play HEVC: on by default, its H.264 breaks up at Discord bitrates
    {"golive_bitrate", 0, 19, 0, 0}, // broadcast.c bitrate_for: 0 recommended, n: n + 1 Mbit/s (wireless)
    {"mic_gain", 0, 10, 5, 5},      // 5 = as captured, 10 = twice
    {"mic_sensitivity", 0, 10, 5, 5}, // 5 = RMS 150, 2 dB more sensitive per step
    {"mic_agc", 0, 1, 1, 1},        // automatic mic level (mic_agc.h)
    {"mute_tv", 0, 1, 1, 1},        // TV silent while a Bluetooth or USB-audio headset has the game sound (game_audio.cpp)
    {"call_volume", 0, 10, 5, 5},   // the voices heard: 5 = as received, 10 = twice
    {"headset_volume", 0, 10, 10, 10}, // 0 = mute; 1..10 = (step - 10) * 4 dB, never boost
    {"call_game_audio", 0, 2, 1, 1}, // Bluetooth in calls: off, duck, full
    {"controller_audio", 0, 1, 0, 0}, // opt-in automatic USB mic/speaker capture during calls
    {"speaker", 0, 4, 0, 0},       // Automatic, console/app, USB controller, Bluetooth, USB audio
    {"microphone", 0, 4, 0, 0},
    {"usb_headset", 0, 3, 0, 0},   // Automatic, Always, Manual, Off; Always/Manual lease during calls
    {"usb_headset_vid", 0, 65535, 0, 0},
    {"usb_headset_pid", 0, 65535, 0, 0},
    {"usb_out_vid", 0, 65535, 0, 0},
    {"usb_out_pid", 0, 65535, 0, 0},
    {"usb_in_vid", 0, 65535, 0, 0},
    {"usb_in_pid", 0, 65535, 0, 0},
    {"notify_dm", 0, 1, 1, 1},      // DMs and mentions (chat.c notify_kind)
    {"notify_server", 0, 2, 1, 1},  // server messages: 0 off, 1 as set in Discord, 2 every one
    {"notify_system", 0, 1, 1, 1},  // PS5 alerts while the app is not on screen
    {"notify_live", 0, 1, 0, 0},    // ... and while Go Live is on (they would be on the stream)
    {"quiet_hours", 0, 4, 0, 0},    // notify.c: no sounds, no PS5 alerts
    {"share_game", 0, 1, 1, 1},     // Discord shows the game in front on this console (gateway.c)
    {"bt_handsfree", 0, 1, 0, 0},   // Bluetooth headset: hands-free for calls even on AirPods (src/bt)
    {"overlay_glance", 0, 2, 1, 1}, // in-game overlay's glance card: 0 off, 1 while someone talks, 2 always
    {"overlay_pill_corner", 0, 3, 1, 1}, // 0 top left, 1 top right, 2 bottom left, 3 bottom right
    {"overlay_card_corner", 0, 3, 1, 1}, // independent talking-card corner; same order
    {"overlay", 0, 1, 1, 1},        // in-game overlay (overlay/, loaded into the system UI): enabled by default
    {"overlay_pos", 0, 5, 0, 0},    // legacy position, retained for older overlays
    {"overlay_open", 0, 1, 0, 0}, // 0 hold Options, 1 custom buttons
    {"overlay_combo", 0, 1048575, 0, 0}, // ShellUI GamePadButtons mask
    {"overlay_hold", 0, 12, 3, 3},  // opening gesture: 0.3 s + this many tenths
    {"overlay_autoload", 0, 1, 0, 0}, // the core starts and the overlay is not loaded: reload the home screen
};
#define COUNT ((int)(sizeof prefs / sizeof *prefs))

// Lock order: io_lock (disk I/O serialization) before lock (in-memory state).
// Readers (prefs_get, prefs_json) take only lock and never wait behind storage.
static pthread_mutex_t io_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static char file[220];
static uint64_t overlay_revision, overlay_preview;

static pref *find(const char *key)
{
    if (!key)
        return NULL;
    for (int i = 0; i < COUNT; i++)
        if (strcmp(prefs[i].key, key) == 0)
            return &prefs[i];
    return NULL;
}

static atomic_int loaded; // a console user's settings are in (prefs_load ran once)

int prefs_loaded(void)
{
    return atomic_load(&loaded);
}

static void parse_pref_line(const char *line, int values[COUNT])
{
    const unsigned char *p = (const unsigned char *)line;
    while (*p && isspace(*p))
        p++;
    if (!*p)
        return;
    char key[64];
    size_t klen = 0;
    while (*p && !isspace(*p)) {
        if (klen + 1 >= sizeof key)
            return;
        key[klen++] = (char)*p++;
    }
    key[klen] = 0;
    if (!*p)
        return;
    while (*p && isspace(*p))
        p++;
    if (!*p)
        return;
    errno = 0;
    char *end = NULL;
    long v = strtol((const char *)p, &end, 10);
    if (end == (const char *)p || errno != 0 || v < INT_MIN || v > INT_MAX)
        return;
    while (*end && isspace((unsigned char)*end))
        end++;
    if (*end)
        return;
    pref *pr = find(key);
    if (pr && v >= pr->min && v <= pr->max)
        values[pr - prefs] = (int)v;
}

static void parse_pref_fd(int fd, int values[COUNT])
{
    char buf[1024], line[256];
    size_t line_len = 0;
    int overflow = 0;
    size_t left = 64 * 1024;
    while (left) {
        ssize_t n = read(fd, buf, left < sizeof buf ? left : sizeof buf);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        left -= (size_t)n;
        for (ssize_t i = 0; i < n; i++) {
            char ch = buf[i];
            if (ch == '\n') {
                if (!overflow) {
                    line[line_len] = 0;
                    parse_pref_line(line, values);
                }
                line_len = 0;
                overflow = 0;
            } else if (!overflow) {
                if (ch == '\0' || line_len + 1 >= sizeof line)
                    overflow = 1;
                else
                    line[line_len++] = ch;
            }
        }
    }
    if (left && line_len > 0 && !overflow) {
        line[line_len] = 0;
        parse_pref_line(line, values);
    }
}

void prefs_load(const char *data_dir, int32_t user)
{
    pthread_mutex_lock(&io_lock);
    if (user < 0 || !data_dir || !*data_dir) {
        pthread_mutex_lock(&lock);
        overlay_preview = 0;
        ++overlay_revision;
        file[0] = 0;
        for (int i = 0; i < COUNT; i++)
            prefs[i].value = prefs[i].def;
        atomic_store(&loaded, 0);
        pthread_mutex_unlock(&lock);
        pthread_mutex_unlock(&io_lock);
        return;
    }
    char path[220];
    int n = snprintf(path, sizeof path, "%s/prefs-%08x", data_dir, (unsigned)user);
    if (n <= 0 || (size_t)n >= sizeof path) {
        pthread_mutex_lock(&lock);
        overlay_preview = 0;
        ++overlay_revision;
        file[0] = 0;
        for (int i = 0; i < COUNT; i++)
            prefs[i].value = prefs[i].def;
        atomic_store(&loaded, 0);
        pthread_mutex_unlock(&lock);
        pthread_mutex_unlock(&io_lock);
        return;
    }
    int values[COUNT];
    for (int i = 0; i < COUNT; i++)
        values[i] = prefs[i].def;
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0 && (errno == ENOENT || errno == EPERM)) {
        // The one file of before per-user settings goes to the first real user who runs.
        char legacy[220];
        int ln = snprintf(legacy, sizeof legacy, "%s/prefs", data_dir);
        if (ln > 0 && (size_t)ln < sizeof legacy && rename(legacy, path) == 0)
            fd = open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW);
    }
    if (fd >= 0) {
        struct stat st;
        if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode))
            parse_pref_fd(fd, values);
        close(fd);
    }
    pthread_mutex_lock(&lock);
    overlay_preview = 0;
    ++overlay_revision;
    snprintf(file, sizeof file, "%s", path);
    for (int i = 0; i < COUNT; i++)
        prefs[i].value = values[i];
    atomic_store(&loaded, 1);
    pthread_mutex_unlock(&lock);
    pthread_mutex_unlock(&io_lock);
}

// parked: remove these read overrides to restore legacy methods, opt-in and choice 2.
// Keep saved integers and accepted ranges for compatibility with older clients.
static int effective_value(const pref *p)
{
    if (!strcmp(p->key, "overlay") && overlay_preview) return 1;
    if (!strcmp(p->key, "controller_audio")) return 0;
    if ((!strcmp(p->key, "speaker") || !strcmp(p->key, "microphone")) && p->value == 2) return 1;
    return p->value;
}

int prefs_get(const char *key)
{
    pthread_mutex_lock(&lock);
    pref *p = find(key);
    int value = p ? effective_value(p) : 0;
    pthread_mutex_unlock(&lock);
    return value;
}

static int sync_parent_dir(const char *path)
{
    char dir[220];
    const char *slash = strrchr(path, '/');
    if (!slash) {
        dir[0] = '.';
        dir[1] = 0;
    } else if (slash == path) {
        dir[0] = '/';
        dir[1] = 0;
    } else {
        size_t len = (size_t)(slash - path);
        if (len >= sizeof dir)
            return -1;
        memcpy(dir, path, len);
        dir[len] = 0;
    }
    int fd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (fd < 0)
        return -1;
    int ok = fsync(fd) == 0;
    if (close(fd) != 0)
        ok = 0;
    return ok ? 0 : -1;
}

static int save_snapshot(const char *path, const int values[COUNT])
{
#ifndef __PROSPERO__
    extern void prefs_test_save_hook(void) __attribute__((weak));
    if (prefs_test_save_hook)
        prefs_test_save_hook();
#endif
    char tmp[240];
    int tn = snprintf(tmp, sizeof tmp, "%s.tmp", path);
    if (tn <= 0 || (size_t)tn >= sizeof tmp)
        return -1;
    char buf[4096];
    size_t len = 0;
    for (int i = 0; i < COUNT; i++) {
        int n = snprintf(buf + len, sizeof buf - len, "%s %d\n", prefs[i].key, values[i]);
        if (n <= 0 || (size_t)n >= sizeof buf - len)
            return -1;
        len += (size_t)n;
    }
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
    int ok = fd >= 0;
    size_t at = 0;
    while (ok && at < len) {
        ssize_t w = write(fd, buf + at, len - at);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0) {
            ok = 0;
            break;
        }
        at += (size_t)w;
    }
    if (ok && fsync(fd) != 0)
        ok = 0;
    if (fd >= 0 && close(fd) != 0)
        ok = 0;
    if (ok && rename(tmp, path) != 0)
        ok = 0;
    if (!ok) {
        remove(tmp);
        LOG("prefs: could not save %s", path);
        return -1;
    }
    // Rename published the snapshot; RAM must follow even if durability is uncertain.
    if (sync_parent_dir(path) != 0)
        LOG("prefs: saved %s, but could not sync parent directory", path);
    return 0;
}

int prefs_set_many(const pref_update *updates, size_t count)
{
    if (!updates || count == 0)
        return -1;
    for (size_t i = 0; i < count; i++) {
        pref *p = find(updates[i].key);
        if (!p || updates[i].value < p->min || updates[i].value > p->max)
            return -1;
    }
    pthread_mutex_lock(&io_lock);
    pthread_mutex_lock(&lock);
    if (!atomic_load(&loaded) || !file[0]) {
        pthread_mutex_unlock(&lock);
        pthread_mutex_unlock(&io_lock);
        return -2;
    }
    char path[220];
    snprintf(path, sizeof path, "%s", file);
    int values[COUNT];
    for (int i = 0; i < COUNT; i++)
        values[i] = prefs[i].value;
    int clear_preview = 0;
    for (size_t i = 0; i < count; i++) {
        pref *p = find(updates[i].key);
        values[p - prefs] = updates[i].value;
        if (!strcmp(updates[i].key, "overlay") || !strcmp(updates[i].key, "speaker") ||
            !strcmp(updates[i].key, "microphone"))
            clear_preview = 1;
    }
    pthread_mutex_unlock(&lock);
    int saved = save_snapshot(path, values);
    if (saved == 0) {
        pthread_mutex_lock(&lock);
        if (clear_preview) {
            ++overlay_revision;
            overlay_preview = 0;
        }
        for (int i = 0; i < COUNT; i++)
            prefs[i].value = values[i];
        pthread_mutex_unlock(&lock);
    }
    pthread_mutex_unlock(&io_lock);
    return saved == 0 ? 0 : -2;
}

int prefs_set(const char *key, int value)
{
    if (!key)
        return -1;
    pref_update u = {key, value};
    return prefs_set_many(&u, 1) == 0 ? 0 : -1;
}

uint64_t prefs_overlay_preview(void)
{
    pthread_mutex_lock(&lock);
    overlay_preview = ++overlay_revision;
    uint64_t token = overlay_preview;
    pthread_mutex_unlock(&lock);
    return token;
}

int prefs_overlay_finish(uint64_t token, const char *route)
{
    if (!route) {
        pthread_mutex_lock(&lock);
        int owned = token && overlay_preview == token;
        if (owned)
            overlay_preview = 0;
        pthread_mutex_unlock(&lock);
        return owned;
    }
    pref *op = find("overlay");
    pref *rp = find(route);
    if (!op || !rp)
        return 0;
    pthread_mutex_lock(&io_lock);
    pthread_mutex_lock(&lock);
    int owned = token && overlay_preview == token && atomic_load(&loaded) && file[0];
    char path[220];
    int values[COUNT];
    if (owned) {
        overlay_preview = 0;
        snprintf(path, sizeof path, "%s", file);
        for (int i = 0; i < COUNT; i++)
            values[i] = prefs[i].value;
        values[op - prefs] = 1;
        values[rp - prefs] = 1;
    }
    pthread_mutex_unlock(&lock);
    if (owned) {
        if (save_snapshot(path, values) == 0) {
            pthread_mutex_lock(&lock);
            op->value = 1;
            rp->value = 1;
            pthread_mutex_unlock(&lock);
        } else {
            owned = 0;
        }
    }
    pthread_mutex_unlock(&io_lock);
    return owned;
}

cJSON *prefs_json(void)
{
    cJSON *o = cJSON_CreateObject();
    pthread_mutex_lock(&lock);
    for (int i = 0; i < COUNT; i++)
        cJSON_AddNumberToObject(o, prefs[i].key, effective_value(&prefs[i]));
    pthread_mutex_unlock(&lock);
    return o;
}
