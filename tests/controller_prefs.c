// SPDX-License-Identifier: AGPL-3.0-or-later
#include "../src/prefs.h"
#include "../src/controller_voice.h"
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
static int fail_dir_sync, durability_logs;

int __real_fsync(int fd);
int __wrap_fsync(int fd)
{
    struct stat st;
    assert(fstat(fd, &st) == 0);
    if (fail_dir_sync && S_ISDIR(st.st_mode)) {
        fail_dir_sync = 0;
        errno = EIO;
        return -1;
    }
    return __real_fsync(fd);
}

void log_printf(const char *format, ...)
{
    if (strstr(format, "could not sync parent directory"))
        ++durability_logs;
}

static pthread_mutex_t hook_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t hook_cv = PTHREAD_COND_INITIALIZER;
static int hook_arm, hook_entered, hook_release;

void prefs_test_save_hook(void)
{
    pthread_mutex_lock(&hook_mu);
    if (hook_arm) {
        hook_entered = 1;
        pthread_cond_broadcast(&hook_cv);
        while (!hook_release)
            pthread_cond_wait(&hook_cv, &hook_mu);
    }
    pthread_mutex_unlock(&hook_mu);
}

static void *slow_save_writer(void *arg)
{
    (void)arg;
    assert(prefs_set("call_volume", 6) == 0);
    return NULL;
}

int main(void)
{
    // R11-14: prefs_set must fail before prefs_load establishes a user file.
    assert(!prefs_loaded());
    assert(prefs_set("call_volume", 8) == -1);
    assert(prefs_get("call_volume") == 5);
    // R6-21: preview never persists, even if another key is saved meanwhile.
    // Ownership is invalidated by explicit overlay writes, including same-value writes.
    // Tested below after prefs_load establishes a real temporary file.
    // Launch once despite repeated direction switches, then release at call end.
    int launched = 0, launches = 0;
    const int picker_requests[] = {0, 1, 0, 1, 0, 1};
    for (unsigned i = 0; i < sizeof picker_requests / sizeof *picker_requests; i++) {
        int want = cv_worker_wanted(1, picker_requests[i], launched, 0);
        if (want && !launched) launches++;
        launched = want;
    }
    assert(launched && launches == 1);
    assert(!cv_worker_wanted(0, 1, launched, 0));
    assert(!cv_worker_wanted(1, 1, launched, 1)); // Explicit pause/stop/reservation.
    assert(!cv_worker_wanted(1, 0, 0, 0));       // No launch before first selection.
    assert(!cv_worker_wanted(0, 1, 0, 0));       // No launch outside a call.
    char directory[] = "/tmp/controller-prefs-test-XXXXXX";
    assert(mkdtemp(directory));
    prefs_load(directory, 1);
    assert(prefs_set("overlay", 0) == 0);
    uint64_t preview = prefs_overlay_preview();assert(prefs_get("overlay") == 1);
    assert(prefs_set("call_volume", 5) == 0);
    prefs_load(directory, 1);assert(prefs_get("overlay") == 0); // crash/restart sees saved baseline
    assert(!prefs_overlay_finish(preview, "speaker"));
    preview = prefs_overlay_preview();assert(prefs_set("overlay", 1) == 0);
    assert(!prefs_overlay_finish(preview, NULL) && prefs_get("overlay") == 1);
    preview = prefs_overlay_preview();assert(prefs_set("overlay", 0) == 0);
    assert(!prefs_overlay_finish(preview, "speaker") && prefs_get("overlay") == 0);
    preview = prefs_overlay_preview();assert(prefs_overlay_finish(preview, "speaker"));
    prefs_load(directory, 1);assert(prefs_get("overlay") == 1 && prefs_get("speaker") == 1);
    assert(prefs_set("speaker", 0) == 0);
    // An explicit route choice made while a pick runs wins over the pick.
    assert(prefs_set("overlay", 0) == 0);
    preview = prefs_overlay_preview();assert(prefs_set("speaker", 3) == 0);
    assert(!prefs_overlay_finish(preview, "speaker") && prefs_get("speaker") == 3 && prefs_get("overlay") == 0);
    assert(prefs_set("speaker", 0) == 0 && prefs_set("overlay", 1) == 0);
    assert(prefs_get("overlay_open") == 0 && prefs_get("overlay_combo") == 0 && prefs_get("overlay_hold") == 3);
    assert(prefs_set("overlay_open", -1) == -1 && prefs_set("overlay_open", 2) == -1);
    assert(prefs_set("overlay_combo", -1) == -1 && prefs_set("overlay_combo", 1048576) == -1);
    assert(prefs_set("overlay_open", 1) == 0 && prefs_set("overlay_combo", 65535) == 0);
    assert(!cv_usb_audio_enabled() && prefs_get("overlay") == 1);
    assert(prefs_get("golive_h265") == 0);
    assert(prefs_set("golive_h265", -1) == -1 && prefs_set("golive_h265", 2) == -1);
    assert(prefs_set("golive_h265", 1) == 0);
    assert(prefs_get("golive_rp_hevc") == 1); // Remote Play H.265 defaults on
    assert(prefs_set("golive_rp_hevc", -1) == -1 && prefs_set("golive_rp_hevc", 2) == -1);
    assert(prefs_set("golive_rp_hevc", 0) == 0);
    assert(prefs_set("golive_method", 1) == 0 && prefs_get("golive_method") == 1);
    assert(prefs_set("speaker", 2) == 0 && prefs_set("microphone", 2) == 0);
    prefs_load(directory, 1); // Go Live prefs persist; legacy route choice 2 stays normalized.
    assert(prefs_get("golive_h265") == 1 && prefs_get("golive_rp_hevc") == 0);
    assert(prefs_get("golive_method") == 1);
    assert(prefs_get("speaker") == 1 && prefs_get("microphone") == 1);
    cJSON *effective = prefs_json();
    assert(cJSON_GetNumberValue(cJSON_GetObjectItem(effective, "golive_method")) == 1);
    assert(cJSON_GetNumberValue(cJSON_GetObjectItem(effective, "golive_h265")) == 1);
    assert(cJSON_GetNumberValue(cJSON_GetObjectItem(effective, "golive_rp_hevc")) == 0);
    assert(cJSON_GetNumberValue(cJSON_GetObjectItem(effective, "speaker")) == 1);
    assert(cJSON_GetNumberValue(cJSON_GetObjectItem(effective, "microphone")) == 1);
    cJSON_Delete(effective);
    assert(prefs_set("speaker", 0) == 0 && prefs_set("microphone", 0) == 0);
    assert(prefs_get("speaker") == 0 && prefs_get("microphone") == 0);
    assert(prefs_set("speaker", 3) == 0);
    assert(prefs_set("microphone", 4) == 0);
    assert(prefs_set("speaker", -1) == -1 && prefs_set("speaker", 5) == -1);
    assert(prefs_set("microphone", -1) == -1 && prefs_set("microphone", 5) == -1);
    assert(prefs_get("usb_headset") == 0 && prefs_get("usb_headset_vid") == 0 && prefs_get("usb_headset_pid") == 0);
    static const char *const usb_keys[] = {"usb_out_vid", "usb_out_pid", "usb_in_vid", "usb_in_pid"};
    static const int usb_values[] = {0x06cb, 0x1595, 0x0b0e, 0x0e37};
    for (unsigned i = 0; i < 4; i++) {
        assert(prefs_get(usb_keys[i]) == 0);
        assert(prefs_set(usb_keys[i], -1) == -1 && prefs_set(usb_keys[i], 65536) == -1);
        assert(prefs_set(usb_keys[i], usb_values[i]) == 0);
    }
    assert(prefs_set("usb_headset", 2) == 0);
    assert(prefs_set("usb_headset_vid", 65535) == 0 && prefs_set("usb_headset_pid", 0x1234) == 0);
    assert(prefs_set("usb_headset", -1) == -1 && prefs_set("usb_headset", 4) == -1);
    assert(prefs_set("usb_headset_vid", -1) == -1 && prefs_set("usb_headset_vid", 65536) == -1);
    assert(prefs_set("usb_headset_pid", -1) == -1 && prefs_set("usb_headset_pid", 65536) == -1);
    assert(prefs_get("headset_volume") == 10);
    assert(prefs_set("headset_volume", 3) == 0);
    assert(prefs_set("headset_volume", 11) == -1);
    assert(prefs_set("headset_volume", -1) == -1);
    assert(prefs_get("controller_audio") == 0);
    assert(prefs_set("controller_audio", 1) == 0);
    assert(prefs_set("controller_audio", 2) == -1);
    assert(prefs_set("controller_audio", -1) == -1);
    prefs_load(directory, 2);
    assert(prefs_get("golive_h265") == 0 && prefs_get("golive_rp_hevc") == 1);
    assert(prefs_get("overlay_open") == 0 && prefs_get("overlay_combo") == 0);
    assert(prefs_get("speaker") == 0 && prefs_get("microphone") == 0);
    assert(prefs_get("headset_volume") == 10);
    assert(prefs_get("controller_audio") == 0);
    for (unsigned i = 0; i < 4; i++) assert(prefs_get(usb_keys[i]) == 0);
    prefs_load(directory, 1);
    assert(prefs_get("usb_headset") == 2 && prefs_get("usb_headset_vid") == 65535 && prefs_get("usb_headset_pid") == 0x1234);
    assert(prefs_get("speaker") == 3 && prefs_get("microphone") == 4);
    assert(prefs_get("headset_volume") == 3);
    assert(prefs_get("controller_audio") == 0);
    assert(prefs_get("overlay_open") == 1 && prefs_get("overlay_combo") == 65535);
    cJSON *json = prefs_json();
    assert(cJSON_GetNumberValue(cJSON_GetObjectItem(json, "overlay_open")) == 1);
    assert(cJSON_GetNumberValue(cJSON_GetObjectItem(json, "overlay_combo")) == 65535);
    assert(cJSON_GetNumberValue(cJSON_GetObjectItem(json, "headset_volume")) == 3);
    assert(cJSON_GetNumberValue(cJSON_GetObjectItem(json, "controller_audio")) == 0);
    assert(cJSON_GetNumberValue(cJSON_GetObjectItem(json, "speaker")) == 3);
    assert(cJSON_GetNumberValue(cJSON_GetObjectItem(json, "microphone")) == 4);
    assert(cJSON_GetNumberValue(cJSON_GetObjectItem(json, "usb_headset")) == 2);
    assert(cJSON_GetNumberValue(cJSON_GetObjectItem(json, "usb_headset_vid")) == 65535);
    assert(cJSON_GetNumberValue(cJSON_GetObjectItem(json, "usb_headset_pid")) == 0x1234);
    for (unsigned i = 0; i < 4; i++) {
        assert(prefs_get(usb_keys[i]) == usb_values[i]);
        assert(cJSON_GetNumberValue(cJSON_GetObjectItem(json, usb_keys[i])) == usb_values[i]);
    }
    cJSON_Delete(json);
    assert(prefs_set("controller_audio", 0) == 0);
    prefs_load(directory, 1);
    assert(prefs_get("controller_audio") == 0);
    char path[256];
    snprintf(path, sizeof path, "%s/prefs-00000001", directory);
    assert(unlink(path) == 0);
    // Old integer-only files omit both routes; they retain Automatic defaults.
    FILE *old = fopen(path, "w");
    assert(old && fputs("controller_audio 1\nheadset_volume 6\n", old) >= 0);
    assert(fclose(old) == 0);
    prefs_load(directory, 1);
    assert(prefs_get("speaker") == 0 && prefs_get("microphone") == 0);
    assert(prefs_get("controller_audio") == 0 && prefs_get("headset_volume") == 6);
    assert(prefs_get("usb_headset") == 0 && prefs_get("usb_headset_vid") == 0 && prefs_get("usb_headset_pid") == 0);
    for (unsigned i = 0; i < 4; i++) assert(prefs_get(usb_keys[i]) == 0);
    old = fopen(path, "w");
    assert(old && fputs("speaker 1\nmicrophone 1\n", old) >= 0);
    assert(fclose(old) == 0);
    prefs_load(directory, 1);
    assert(prefs_get("speaker") == 1 && prefs_get("microphone") == 1);
    assert(unlink(path) == 0);
    // R1-11: user < 0 must not migrate legacy prefs or mark prefs loaded.
    {
        char legacy[256], neg[256];
        snprintf(legacy, sizeof legacy, "%s/prefs", directory);
        snprintf(neg, sizeof neg, "%s/prefs-ffffffff", directory);
        FILE *lf = fopen(legacy, "w");
        assert(lf && fputs("call_volume 9\n", lf) >= 0 && fclose(lf) == 0);
        prefs_load(directory, -1);
        assert(!prefs_loaded() && prefs_get("call_volume") == 5);
        assert(prefs_set("call_volume", 8) == -1 && prefs_get("call_volume") == 5);
        struct stat st;
        assert(stat(legacy, &st) == 0 && stat(neg, &st) != 0);
        prefs_load(directory, 1);
        assert(prefs_loaded() && prefs_get("call_volume") == 9);
        assert(stat(legacy, &st) != 0 && stat(path, &st) == 0);
    }
    // R11-13: malformed/overflow/overlong lines are skipped without dropping later settings.
    {
        FILE *cf = fopen(path, "w");
        assert(cf);
        assert(fputs("call_volume 7\n", cf) >= 0);
        assert(fputs("not_a_pair\n", cf) >= 0);
        assert(fputs("mic_gain 99999999999999999999999999999\n", cf) >= 0);
        assert(fputs("mic_gain 4junk\n", cf) >= 0);
        assert(fputs("headset_volume 99\n", cf) >= 0);
        char long_line[400];
        memset(long_line, 'a', sizeof long_line - 4);
        memcpy(long_line + sizeof long_line - 4, " 1\n", 4);
        assert(fputs(long_line, cf) >= 0);
        assert(fputs("mic_gain 8\n", cf) >= 0);
        assert(fclose(cf) == 0);
        prefs_load(directory, 1);
        assert(prefs_get("call_volume") == 7 && prefs_get("mic_gain") == 8 && prefs_get("headset_volume") == 10);
    }
    // R12-3: a FIFO at the prefs path must not block prefs_load.
    {
        char fifo[256];
        snprintf(fifo, sizeof fifo, "%s/prefs-00000003", directory);
        assert(mkfifo(fifo, 0600) == 0);
        alarm(2);
        prefs_load(directory, 3);
        alarm(0);
        assert(prefs_loaded() && prefs_get("call_volume") == 5);
        assert(unlink(fifo) == 0);
    }
    // Aggregate reads stop before an oversized tail can override a valid prefix.
    {
        char large[256];
        snprintf(large, sizeof large, "%s/prefs-00000004", directory);
        FILE *f = fopen(large, "w");
        assert(f && fputs("call_volume 3\n", f) >= 0);
        for (int i = 0; i < 65536; i++) assert(fputc(' ', f) != EOF);
        assert(fputs("\ncall_volume 10\n", f) >= 0 && fclose(f) == 0);
        prefs_load(directory, 4);
        assert(prefs_get("call_volume") == 3);
        assert(unlink(large) == 0);
    }
    // R1-9: prefs_get must not block while prefs_set is doing disk I/O.
    {
        prefs_load(directory, 1);
        assert(prefs_get("call_volume") == 7);
        pthread_mutex_lock(&hook_mu);
        hook_arm = 1;
        hook_entered = 0;
        hook_release = 0;
        pthread_mutex_unlock(&hook_mu);
        pthread_t w;
        assert(pthread_create(&w, NULL, slow_save_writer, NULL) == 0);
        pthread_mutex_lock(&hook_mu);
        while (!hook_entered)
            pthread_cond_wait(&hook_cv, &hook_mu);
        pthread_mutex_unlock(&hook_mu);
        alarm(2);
        assert(prefs_get("call_volume") == 7);
        alarm(0);
        pthread_mutex_lock(&hook_mu);
        hook_release = 1;
        hook_arm = 0;
        pthread_cond_broadcast(&hook_cv);
        pthread_mutex_unlock(&hook_mu);
        assert(pthread_join(w, NULL) == 0);
        assert(prefs_get("call_volume") == 6);
    }
    // A directory sync failure after rename must not reject published settings.
    {
        pref_update updates[] = {{"call_volume", 9}, {"mic_gain", 3}};
        int logs_before = durability_logs;
        fail_dir_sync = 1;
        assert(prefs_set_many(updates, sizeof updates / sizeof *updates) == 0);
        assert(!fail_dir_sync && durability_logs == logs_before + 1);
        assert(prefs_get("call_volume") == 9 && prefs_get("mic_gain") == 3);
        assert(prefs_set("headset_volume", 4) == 0);
        prefs_load(directory, 1);
        assert(prefs_get("call_volume") == 9 && prefs_get("mic_gain") == 3);
        assert(prefs_get("headset_volume") == 4);
    }
    // R11-14: save failure returns -1 and leaves in-memory value untouched.
    {
        char gone[] = "/tmp/controller-prefs-gone-XXXXXX";
        assert(mkdtemp(gone));
        prefs_load(gone, 1);
        assert(prefs_set("call_volume", 4) == 0);
        char gone_file[256];
        snprintf(gone_file, sizeof gone_file, "%s/prefs-00000001", gone);
        assert(unlink(gone_file) == 0 && rmdir(gone) == 0);
        assert(prefs_set("call_volume", 2) == -1);
        assert(prefs_get("call_volume") == 4);
    }
    assert(unlink(path) == 0);
    assert(rmdir(directory) == 0);
    puts("Controller/route preferences: defaults, integer bounds, per-user persistence, JSON, "
         "disable reload and old-file Automatic defaults passed");
    return 0;
}
