// SPDX-License-Identifier: AGPL-3.0-or-later
#include "prefs.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <stdatomic.h>

#include "log.h"

typedef struct {
    const char *key;
    int min, max, def;
    int value;
} pref;

static pref prefs[] = {
    {"golive_quality", 0, 3, 0, 0}, // broadcast.h bc_profile: 720p30, 720p60, 1080p30, 1080p60
    {"golive_method", 0, 1, 0, 0}, // parked: effective_value forces 0; restore it and broadcast.c to enable Remote Play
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

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static char file[220];
static uint64_t overlay_revision, overlay_preview;

static pref *find(const char *key)
{
    for (int i = 0; i < COUNT; i++)
        if (strcmp(prefs[i].key, key) == 0)
            return &prefs[i];
    return NULL;
}

static atomic_int loaded; // a console user's settings are in (prefs_load ran once)

int prefs_loaded(void)
{
    return loaded;
}

void prefs_load(const char *data_dir, int32_t user)
{
    pthread_mutex_lock(&lock);
    overlay_preview = 0;
    ++overlay_revision;
    snprintf(file, sizeof file, "%s/prefs-%08x", data_dir, (unsigned)user);
    for (int i = 0; i < COUNT; i++)
        prefs[i].value = prefs[i].def;
    FILE *f = fopen(file, "r");
    if (!f) { // the one file of before per-user settings goes to the first user who runs
        char legacy[220];
        snprintf(legacy, sizeof legacy, "%s/prefs", data_dir);
        if (rename(legacy, file) == 0)
            f = fopen(file, "r");
    }
    if (!f) {
        loaded = 1;
        pthread_mutex_unlock(&lock);
        return;
    }
    char key[64];
    int v;
    while (fscanf(f, "%63s %d", key, &v) == 2) {
        pref *p = find(key);
        if (p && v >= p->min && v <= p->max)
            p->value = v;
    }
    fclose(f);
    loaded = 1;
    pthread_mutex_unlock(&lock);
}

// parked: remove these read overrides to restore legacy methods, opt-in and choice 2.
// Keep saved integers and accepted ranges for compatibility with older clients.
static int effective_value(const pref *p)
{
    if (!strcmp(p->key, "overlay") && overlay_preview) return 1;
    if (!strcmp(p->key, "golive_method") || !strcmp(p->key, "controller_audio")) return 0;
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

static void save_locked(void)
{
    char tmp[240];
    snprintf(tmp, sizeof tmp, "%s.tmp", file);
    FILE *f = fopen(tmp, "w");
    int ok = f != NULL;
    for (int i = 0; ok && i < COUNT; i++)
        ok = fprintf(f, "%s %d\n", prefs[i].key, prefs[i].value) > 0;
    if (f && fclose(f) != 0)
        ok = 0;
    if (!ok || rename(tmp, file) != 0) {
        remove(tmp);
        LOG("prefs: could not save %s", file);
    }
}

int prefs_set(const char *key, int value)
{
    pref *p = find(key);
    if (!p || value < p->min || value > p->max) return -1;
    pthread_mutex_lock(&lock);
    // An explicit overlay or route choice supersedes a pending relay pick.
    if (!strcmp(key, "overlay") || !strcmp(key, "speaker") || !strcmp(key, "microphone")) {
        ++overlay_revision;
        overlay_preview = 0;
    }
    p->value = value;
    save_locked();
    pthread_mutex_unlock(&lock);
    return 0;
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
    pthread_mutex_lock(&lock);
    int owned = token && overlay_preview == token;
    if (owned) {
        overlay_preview = 0;
        if (route) {
            find("overlay")->value = 1;
            find(route)->value = 1;
            save_locked();
        }
    }
    pthread_mutex_unlock(&lock);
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
