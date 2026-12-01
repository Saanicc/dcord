// SPDX-License-Identifier: AGPL-3.0-or-later
#include "../src/prefs.h"
#include "../src/controller_voice.h"
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
void log_printf(const char *format, ...)
{
    (void)format;
}
int main(void)
{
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
    assert(prefs_set("golive_method", 1) == 0 && prefs_get("golive_method") == 0);
    assert(prefs_set("speaker", 2) == 0 && prefs_set("microphone", 2) == 0);
    prefs_load(directory, 1); // Legacy values remain accepted on disk, but reads are normalized.
    assert(prefs_get("speaker") == 1 && prefs_get("microphone") == 1);
    cJSON *effective = prefs_json();
    assert(cJSON_GetNumberValue(cJSON_GetObjectItem(effective, "golive_method")) == 0);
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
    assert(rmdir(directory) == 0);
    puts("Controller/route preferences: defaults, integer bounds, per-user persistence, JSON, "
         "disable reload and old-file Automatic defaults passed");
    return 0;
}
