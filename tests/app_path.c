// SPDX-License-Identifier: AGPL-3.0-or-later
#include "app_path.h"
#include "core_key.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int fake_stat(const char *path, struct stat *st)
{
    memset(st, 0, sizeof *st);
    if (!strcmp(path, "/install") || !strcmp(path, "/install/assets") || !strcmp(path, "/data/custom") ||
        !strcmp(path, "/sx") || !strcmp(path, "/sx/assets")) st->st_mode = S_IFDIR;
    else if (!strcmp(path, "/install/sce_sys/param.json") || !strcmp(path, "/sx/sce_sys/param.json")) st->st_mode = S_IFREG;
    else return -1;
    return 0;
}
int main(void)
{
    assert(app_path_mount_match("/mnt/sandbox/PPSA99072_000/app0"));
    assert(app_path_mount_match("/mnt/sandbox/PPSA99072_999/app0"));
    const char *bad[] = {"", "/mnt/sandbox/PPSA99072_00/app0", "/mnt/sandbox/PPSA99072_0000/app0",
                         "/mnt/sandbox/PPSA99072_12x/app0", "/mnt/sandbox/PPSA99072_123/app0/",
                         "/mnt/sandbox/PPSA99073_123/app0"};
    for (size_t i = 0; i < sizeof bad / sizeof *bad; ++i) assert(!app_path_mount_match(bad[i]));
    char path[APP_PATH_CAP];
    assert(app_path_mount_source("/user/data/custom", 88, path, sizeof path, fake_stat));
    assert(!strcmp(path, "/data/custom"));
    assert(app_path_mount_source("/user/data/absent", 88, path, sizeof path, fake_stat));
    assert(!strcmp(path, "/user/data/absent")); // absent alias must remain intact
    assert(!app_path_mount_source("/install", 9, path, sizeof path, fake_stat));
    assert(!app_path_mount_source("relative", 88, path, sizeof path, fake_stat));
    assert(app_path_candidate(0, path, sizeof path) && !strcmp(path, "/data/homebrew/PPSA99072"));
    assert(app_path_candidate(1, path, sizeof path) && !strcmp(path, "/mnt/usb0/homebrew/PPSA99072"));
    assert(app_path_candidate(8, path, sizeof path) && !strcmp(path, "/mnt/usb7/homebrew/PPSA99072"));
    assert(app_path_candidate(9, path, sizeof path) && !strcmp(path, "/mnt/ext0/homebrew/PPSA99072"));
    assert(app_path_candidate(10, path, sizeof path) && !strcmp(path, "/mnt/ext1/homebrew/PPSA99072"));
    assert(!app_path_candidate(11, path, sizeof path));
    assert(!app_path_candidate(0, path, 2));
    assert(app_path_valid("/install", fake_stat));
    assert(!app_path_valid("/missing", fake_stat));
    assert(!app_path_valid("/install/assets", fake_stat));
    // ShadowMount: /app0 -> /sx (a mount) -> /install (real folder); an image source stops the walk.
    const char *on[] = {"/mnt/sandbox/PPSA99072_000/app0", "/sx", "/install"};
    const char *from[] = {"/sx", "/install", "/dev/lvd2"};
    snprintf(path, sizeof path, "/sx");
    assert(app_path_follow(path, sizeof path, on, from, 3, 88, fake_stat) == 1 && !strcmp(path, "/install"));
    const char *loop_on[] = {"/sx"}, *loop_from[] = {"/sx"};
    snprintf(path, sizeof path, "/sx");
    assert(app_path_follow(path, sizeof path, loop_on, loop_from, 1, 88, fake_stat) == 0 && !strcmp(path, "/sx"));

    char dir[] = "/tmp/dcord-key-XXXXXX";
    assert(mkdtemp(dir));
    unsigned char raw[32] = {1};
    assert(core_key_make(dir, raw) == 0);
    snprintf(path, sizeof path, "%s/control.key", dir);
    char original[CORE_KEY_LEN], repaired[CORE_KEY_LEN];
    FILE *f = fopen(path, "rb");
    assert(f && fread(original, 1, sizeof original, f) == sizeof original);
    fclose(f);
    assert(core_key_ok(original, sizeof original));
    f = fopen(path, "wb");
    assert(f && fputs("wrong", f) >= 0);
    fclose(f);
    core_key_keep();
    f = fopen(path, "rb");
    assert(f && fread(repaired, 1, sizeof repaired, f) == sizeof repaired);
    fclose(f);
    assert(!memcmp(original, repaired, sizeof original));
    f = fopen(path, "wb");
    memset(repaired, 'x', sizeof repaired);
    assert(f && fwrite(repaired, 1, sizeof repaired, f) == sizeof repaired);
    fclose(f);
    core_key_keep(); // Correct length, wrong contents: repair with the same boot key.
    f = fopen(path, "rb");
    assert(f && fread(repaired, 1, sizeof repaired, f) == sizeof repaired);
    fclose(f);
    assert(!memcmp(original, repaired, sizeof original));
    assert(unlink(path) == 0);
    core_key_keep();
    assert(!*core_key_error());
    assert(unlink(path) == 0);
    assert(rmdir(dir) == 0);
    char moved[] = "/tmp/dcord-key-moved-XXXXXX";
    assert(mkdtemp(moved));
    raw[0] = 99; // A later write must retain the first boot key.
    assert(core_key_make(moved, raw) == 0);
    snprintf(path, sizeof path, "%s/control.key", moved);
    f = fopen(path, "rb");
    assert(f && fread(repaired, 1, sizeof repaired, f) == sizeof repaired);
    fclose(f);
    assert(!memcmp(original, repaired, sizeof original));
    assert(unlink(path) == 0 && rmdir(moved) == 0);
    assert(core_key_make("/nonexistent-dcord-test-folder", raw) != 0);
    assert(strstr(core_key_error(), "cannot write /nonexistent-dcord-test-folder/control.key:"));
    assert(core_key_ok(original, sizeof original));
    return 0;
}
