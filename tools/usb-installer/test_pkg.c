// SPDX-License-Identifier: AGPL-3.0-or-later
// Host unit tests for tools/usb-installer/pkg.c.
#if !defined(_POSIX_C_SOURCE) && !defined(_GNU_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "pkg.h"

#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <zlib.h>

void pkg_set_usb_roots_for_test(const char *const *roots);

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "test_pkg:%d: failed: %s\n", __LINE__, #cond);                         \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

typedef struct {
    const char *name;
    const void *data;
    size_t len;
} zip_entry;

static void write_le16(FILE *f, uint16_t v)
{
    unsigned char b[2] = {(unsigned char)(v & 0xffu), (unsigned char)((v >> 8) & 0xffu)};
    CHECK(fwrite(b, 1, sizeof b, f) == sizeof b);
}

static void write_le32(FILE *f, uint32_t v)
{
    unsigned char b[4] = {
        (unsigned char)(v & 0xffu),
        (unsigned char)((v >> 8) & 0xffu),
        (unsigned char)((v >> 16) & 0xffu),
        (unsigned char)((v >> 24) & 0xffu),
    };
    CHECK(fwrite(b, 1, sizeof b, f) == sizeof b);
}

// Writes a valid stored-entry zip fixture (method 0, CRC-32 checked).
static void make_zip(const char *path, const zip_entry *entries, size_t count)
{
    CHECK(count <= 64);
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL);

    uint32_t offsets[64];
    uint32_t crcs[64];
    uint32_t pos = 0;

    for (size_t i = 0; i < count; i++) {
        size_t nlen = strlen(entries[i].name);
        CHECK(nlen <= 0xffffu && entries[i].len <= 0xffffffffu);
        uint32_t len = (uint32_t)entries[i].len;
        uint32_t crc = len ? (uint32_t)crc32(0, (const Bytef *)entries[i].data, (uInt)len) : 0u;
        offsets[i] = pos;
        crcs[i] = crc;

        write_le32(f, 0x04034b50u);
        write_le16(f, 20u);
        write_le16(f, 0u);
        write_le16(f, 0u); // stored
        write_le16(f, 0u);
        write_le16(f, 0u);
        write_le32(f, crc);
        write_le32(f, len);
        write_le32(f, len);
        write_le16(f, (uint16_t)nlen);
        write_le16(f, 0u);
        CHECK(fwrite(entries[i].name, 1, nlen, f) == nlen);
        if (len)
            CHECK(fwrite(entries[i].data, 1, len, f) == len);
        pos += 30u + (uint32_t)nlen + len;
    }

    uint32_t cd_offset = pos;
    uint32_t cd_size = 0;
    for (size_t i = 0; i < count; i++) {
        size_t nlen = strlen(entries[i].name);
        uint32_t len = (uint32_t)entries[i].len;

        write_le32(f, 0x02014b50u);
        write_le16(f, 20u);
        write_le16(f, 20u);
        write_le16(f, 0u);
        write_le16(f, 0u); // stored
        write_le16(f, 0u);
        write_le16(f, 0u);
        write_le32(f, crcs[i]);
        write_le32(f, len);
        write_le32(f, len);
        write_le16(f, (uint16_t)nlen);
        write_le16(f, 0u);
        write_le16(f, 0u);
        write_le16(f, 0u);
        write_le16(f, 0u);
        write_le32(f, 0u);
        write_le32(f, offsets[i]);
        CHECK(fwrite(entries[i].name, 1, nlen, f) == nlen);
        cd_size += 46u + (uint32_t)nlen;
    }

    write_le32(f, 0x06054b50u);
    write_le16(f, 0u);
    write_le16(f, 0u);
    write_le16(f, (uint16_t)count);
    write_le16(f, (uint16_t)count);
    write_le32(f, cd_size);
    write_le32(f, cd_offset);
    write_le16(f, 0u);
    CHECK(fclose(f) == 0);
}

static void write_raw(const char *path, const char *text)
{
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL);
    size_t n = strlen(text);
    CHECK(fwrite(text, 1, n, f) == n);
    CHECK(fclose(f) == 0);
}

static void rm_rf(const char *path)
{
    struct stat st;
    if (lstat(path, &st) != 0)
        return;
    if (!S_ISDIR(st.st_mode)) {
        CHECK(unlink(path) == 0);
        return;
    }
    DIR *d = opendir(path);
    CHECK(d != NULL);
    for (struct dirent *e; (e = readdir(d)) != NULL;) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        char child[1024];
        int n = snprintf(child, sizeof child, "%s/%s", path, e->d_name);
        CHECK(n > 0 && (size_t)n < sizeof child);
        rm_rf(child);
    }
    CHECK(closedir(d) == 0);
    CHECK(rmdir(path) == 0);
}

static int path_exists(const char *path)
{
    struct stat st;
    return lstat(path, &st) == 0;
}

static void join_path(char *out, size_t cap, const char *a, const char *b)
{
    int n = snprintf(out, cap, "%s/%s", a, b);
    CHECK(n > 0 && (size_t)n < cap);
}

static uint64_t prog_done;
static uint64_t prog_total;
static unsigned prog_calls;

static void on_progress(uint64_t done, uint64_t total)
{
    prog_done = done;
    prog_total = total;
    prog_calls++;
}

static const unsigned char fake_elf[] = {0x7fu, 'E', 'L', 'F', 0x02u, 0x01u, 0x01u, 0x00u};
static const char good_param[] =
    "{\"nested\":{\"titleId\":\"WRONG\"},\"titleId\":\"" PKG_TITLE "\",\"versionFileUri\":\"\"}";

static void make_valid_dcord_zip(const char *path)
{
    static const char eboot[] = "eboot-body";
    static const char ver[] = "0.5.0\nextra-line\n";
    const zip_entry entries[] = {
        {PKG_TITLE "/", "", 0},
        {PKG_TITLE "/eboot.bin", eboot, sizeof eboot - 1},
        {PKG_TITLE "/sce_sys/", "", 0},
        {PKG_TITLE "/sce_sys/param.json", good_param, sizeof good_param - 1},
        {PKG_TITLE "/version.txt", ver, sizeof ver - 1},
        {PKG_TITLE "/assets/", "", 0},
        {PKG_TITLE "/assets/dcord.elf", fake_elf, sizeof fake_elf},
    };
    make_zip(path, entries, sizeof entries / sizeof *entries);
}

static void test_find(const char *tmp)
{
    char usb0[512], usb1[512], sub[600], missing_root[512];
    join_path(usb0, sizeof usb0, tmp, "usb0");
    join_path(usb1, sizeof usb1, tmp, "usb1");
    join_path(missing_root, sizeof missing_root, tmp, "usb2-absent");
    CHECK(mkdir(usb0, 0700) == 0);
    CHECK(mkdir(usb1, 0700) == 0);

    const char *const roots[] = {usb0, usb1, missing_root, NULL};
    pkg_set_usb_roots_for_test(roots);

    char out[512], why[256];

    // Empty roots -> none found.
    CHECK(pkg_find(out, sizeof out, why, sizeof why) == -1);
    CHECK(strcmp(why, "No Dcord zip in the root of a USB drive") == 0);

    // Non-Dcord zip, mixed-prefix zip, bogus file, nested zip and symlink must all be ignored.
    char other_zip[640], mixed_zip[640], bogus_zip[640], nested_zip[640], link_zip[640];
    join_path(other_zip, sizeof other_zip, usb0, "other.zip");
    const zip_entry other_entries[] = {{"OTHER1234/file.txt", "hi", 2}};
    make_zip(other_zip, other_entries, 1);

    join_path(mixed_zip, sizeof mixed_zip, usb0, "mixed.zip");
    const zip_entry mixed_entries[] = {
        {PKG_TITLE "/eboot.bin", "boot", 4},
        {"stray.txt", "no", 2},
    };
    make_zip(mixed_zip, mixed_entries, 2);

    join_path(bogus_zip, sizeof bogus_zip, usb0, "corrupt.zip");
    write_raw(bogus_zip, "not actually a zip archive at all");

    join_path(sub, sizeof sub, usb0, "subdir");
    CHECK(mkdir(sub, 0700) == 0);
    join_path(nested_zip, sizeof nested_zip, sub, "nested.zip");
    make_valid_dcord_zip(nested_zip);

    join_path(link_zip, sizeof link_zip, usb0, "symlink.zip");
    CHECK(symlink(nested_zip, link_zip) == 0);

    CHECK(pkg_find(out, sizeof out, why, sizeof why) == -1);
    CHECK(strcmp(why, "No Dcord zip in the root of a USB drive") == 0);

    // One qualifying zip with uppercase .ZIP extension -> found.
    char valid1[640];
    join_path(valid1, sizeof valid1, usb1, "Dcord-v0.5.0.ZIP");
    make_valid_dcord_zip(valid1);

    CHECK(pkg_find(out, sizeof out, why, sizeof why) == 0);
    CHECK(strcmp(out, valid1) == 0);
    CHECK(why[0] == '\0');

    // Second qualifying zip on another root -> several.
    char valid2[640];
    join_path(valid2, sizeof valid2, usb0, "dcord-second.zip");
    make_valid_dcord_zip(valid2);

    CHECK(pkg_find(out, sizeof out, why, sizeof why) == -1);
    CHECK(strcmp(why, "Several Dcord zips on USB: keep one") == 0);
    CHECK(out[0] == '\0');

    // Clean up second zip and verify finding one again.
    CHECK(unlink(valid2) == 0);
    CHECK(pkg_find(out, sizeof out, why, sizeof why) == 0);
    CHECK(strcmp(out, valid1) == 0);

    pkg_set_usb_roots_for_test(NULL);
}

static void test_unpack(const char *tmp)
{
    char zip[640], staging[640], check_path[768], version[64], why[256];

    // 1. Valid unpack returns version, reports progress, populates staging/PPSA99072/.
    join_path(zip, sizeof zip, tmp, "valid.zip");
    make_valid_dcord_zip(zip);
    join_path(staging, sizeof staging, tmp, "stage-ok");

    prog_done = 0;
    prog_total = 0;
    prog_calls = 0;
    CHECK(pkg_unpack(zip, staging, version, sizeof version, on_progress, why, sizeof why) == 0);
    CHECK(strcmp(version, "0.5.0") == 0);
    CHECK(why[0] == '\0');
    CHECK(prog_calls > 0 && prog_total > 0 && prog_done == prog_total);

    join_path(check_path, sizeof check_path, staging, PKG_TITLE "/eboot.bin");
    CHECK(path_exists(check_path));
    join_path(check_path, sizeof check_path, staging, PKG_TITLE "/assets/dcord.elf");
    CHECK(path_exists(check_path));

    // 2. Existing staging refused without deleting it.
    CHECK(pkg_unpack(zip, staging, version, sizeof version, NULL, why, sizeof why) == -1);
    CHECK(why[0] != '\0');
    CHECK(version[0] == '\0');
    CHECK(path_exists(staging));
    CHECK(path_exists(check_path));
    rm_rf(staging);

    // 3. Missing dcord.elf -> -1 and staging removed.
    join_path(zip, sizeof zip, tmp, "no-elf.zip");
    const zip_entry no_elf[] = {
        {PKG_TITLE "/eboot.bin", "boot", 4},
        {PKG_TITLE "/sce_sys/param.json", good_param, sizeof good_param - 1},
        {PKG_TITLE "/version.txt", "0.5.0\n", 6},
    };
    make_zip(zip, no_elf, sizeof no_elf / sizeof *no_elf);
    join_path(staging, sizeof staging, tmp, "stage-no-elf");
    CHECK(pkg_unpack(zip, staging, version, sizeof version, NULL, why, sizeof why) == -1);
    CHECK(why[0] != '\0');
    CHECK(version[0] == '\0');
    CHECK(!path_exists(staging));

    // 4. Non-ELF dcord.elf -> -1 and staging removed.
    join_path(zip, sizeof zip, tmp, "bad-elf.zip");
    const zip_entry bad_elf[] = {
        {PKG_TITLE "/eboot.bin", "boot", 4},
        {PKG_TITLE "/sce_sys/param.json", good_param, sizeof good_param - 1},
        {PKG_TITLE "/version.txt", "0.5.0\n", 6},
        {PKG_TITLE "/assets/dcord.elf", "NOT_ELF!", 8},
    };
    make_zip(zip, bad_elf, sizeof bad_elf / sizeof *bad_elf);
    join_path(staging, sizeof staging, tmp, "stage-bad-elf");
    CHECK(pkg_unpack(zip, staging, version, sizeof version, NULL, why, sizeof why) == -1);
    CHECK(why[0] != '\0');
    CHECK(version[0] == '\0');
    CHECK(!path_exists(staging));

    // 5. Wrong titleId -> -1 and staging removed.
    join_path(zip, sizeof zip, tmp, "wrong-title.zip");
    static const char wrong_param[] = "{\"titleId\":\"PPSA00001\"}";
    const zip_entry wrong_title[] = {
        {PKG_TITLE "/eboot.bin", "boot", 4},
        {PKG_TITLE "/sce_sys/param.json", wrong_param, sizeof wrong_param - 1},
        {PKG_TITLE "/version.txt", "0.5.0\n", 6},
        {PKG_TITLE "/assets/dcord.elf", fake_elf, sizeof fake_elf},
    };
    make_zip(zip, wrong_title, sizeof wrong_title / sizeof *wrong_title);
    join_path(staging, sizeof staging, tmp, "stage-wrong-title");
    CHECK(pkg_unpack(zip, staging, version, sizeof version, NULL, why, sizeof why) == -1);
    CHECK(why[0] != '\0');
    CHECK(version[0] == '\0');
    CHECK(!path_exists(staging));

    // 6. Nested-only titleId (not top-level) -> -1 and staging removed.
    join_path(zip, sizeof zip, tmp, "nested-title.zip");
    static const char nested_param[] = "{\"other\":{\"titleId\":\"" PKG_TITLE "\"}}";
    const zip_entry nested_title[] = {
        {PKG_TITLE "/eboot.bin", "boot", 4},
        {PKG_TITLE "/sce_sys/param.json", nested_param, sizeof nested_param - 1},
        {PKG_TITLE "/version.txt", "0.5.0\n", 6},
        {PKG_TITLE "/assets/dcord.elf", fake_elf, sizeof fake_elf},
    };
    make_zip(zip, nested_title, sizeof nested_title / sizeof *nested_title);
    join_path(staging, sizeof staging, tmp, "stage-nested-title");
    CHECK(pkg_unpack(zip, staging, version, sizeof version, NULL, why, sizeof why) == -1);
    CHECK(why[0] != '\0');
    CHECK(!path_exists(staging));

    // 7. Bad version.txt (> 63 chars and non-printable) -> -1 and staging removed.
    join_path(zip, sizeof zip, tmp, "long-ver.zip");
    static const char long_ver[] =
        "0123456789012345678901234567890123456789012345678901234567890123\n";
    const zip_entry long_ver_entries[] = {
        {PKG_TITLE "/eboot.bin", "boot", 4},
        {PKG_TITLE "/sce_sys/param.json", good_param, sizeof good_param - 1},
        {PKG_TITLE "/version.txt", long_ver, sizeof long_ver - 1},
        {PKG_TITLE "/assets/dcord.elf", fake_elf, sizeof fake_elf},
    };
    make_zip(zip, long_ver_entries, sizeof long_ver_entries / sizeof *long_ver_entries);
    join_path(staging, sizeof staging, tmp, "stage-long-ver");
    CHECK(pkg_unpack(zip, staging, version, sizeof version, NULL, why, sizeof why) == -1);
    CHECK(why[0] != '\0');
    CHECK(!path_exists(staging));

    join_path(zip, sizeof zip, tmp, "ctrl-ver.zip");
    static const char ctrl_ver[] = "0.5\x01.0\n";
    const zip_entry ctrl_ver_entries[] = {
        {PKG_TITLE "/eboot.bin", "boot", 4},
        {PKG_TITLE "/sce_sys/param.json", good_param, sizeof good_param - 1},
        {PKG_TITLE "/version.txt", ctrl_ver, sizeof ctrl_ver - 1},
        {PKG_TITLE "/assets/dcord.elf", fake_elf, sizeof fake_elf},
    };
    make_zip(zip, ctrl_ver_entries, sizeof ctrl_ver_entries / sizeof *ctrl_ver_entries);
    join_path(staging, sizeof staging, tmp, "stage-ctrl-ver");
    CHECK(pkg_unpack(zip, staging, version, sizeof version, NULL, why, sizeof why) == -1);
    CHECK(why[0] != '\0');
    CHECK(!path_exists(staging));

    // 8. Missing eboot.bin -> -1 and staging removed.
    join_path(zip, sizeof zip, tmp, "no-eboot.zip");
    const zip_entry no_eboot[] = {
        {PKG_TITLE "/sce_sys/param.json", good_param, sizeof good_param - 1},
        {PKG_TITLE "/version.txt", "0.5.0\n", 6},
        {PKG_TITLE "/assets/dcord.elf", fake_elf, sizeof fake_elf},
    };
    make_zip(zip, no_eboot, sizeof no_eboot / sizeof *no_eboot);
    join_path(staging, sizeof staging, tmp, "stage-no-eboot");
    CHECK(pkg_unpack(zip, staging, version, sizeof version, NULL, why, sizeof why) == -1);
    CHECK(why[0] != '\0');
    CHECK(!path_exists(staging));

    // 9. Escaped-NUL suffix in titleId -> -1 and staging removed; literal \\u0000 in
    // another field still unpacks.
    join_path(zip, sizeof zip, tmp, "nul-title.zip");
    static const char nul_param[] = "{\"titleId\":\"" PKG_TITLE "\\u0000extra\"}";
    const zip_entry nul_title[] = {
        {PKG_TITLE "/eboot.bin", "boot", 4},
        {PKG_TITLE "/sce_sys/param.json", nul_param, sizeof nul_param - 1},
        {PKG_TITLE "/version.txt", "0.5.0\n", 6},
        {PKG_TITLE "/assets/dcord.elf", fake_elf, sizeof fake_elf},
    };
    make_zip(zip, nul_title, sizeof nul_title / sizeof *nul_title);
    join_path(staging, sizeof staging, tmp, "stage-nul-title");
    CHECK(pkg_unpack(zip, staging, version, sizeof version, NULL, why, sizeof why) == -1);
    CHECK(why[0] != '\0');
    CHECK(version[0] == '\0');
    CHECK(!path_exists(staging));

    join_path(zip, sizeof zip, tmp, "escaped-bs-title.zip");
    static const char escaped_bs_param[] =
        "{\"note\":\"\\\\u0000\",\"titleId\":\"" PKG_TITLE "\"}";
    const zip_entry escaped_bs_entries[] = {
        {PKG_TITLE "/eboot.bin", "boot", 4},
        {PKG_TITLE "/sce_sys/param.json", escaped_bs_param, sizeof escaped_bs_param - 1},
        {PKG_TITLE "/version.txt", "0.5.0\n", 6},
        {PKG_TITLE "/assets/dcord.elf", fake_elf, sizeof fake_elf},
    };
    make_zip(zip, escaped_bs_entries, sizeof escaped_bs_entries / sizeof *escaped_bs_entries);
    join_path(staging, sizeof staging, tmp, "stage-escaped-bs");
    CHECK(pkg_unpack(zip, staging, version, sizeof version, NULL, why, sizeof why) == 0);
    CHECK(strcmp(version, "0.5.0") == 0);
    rm_rf(staging);

    // 10. Symlinked zip -> -1 and staging removed.
    char valid_zip[640], link_zip[640];
    join_path(valid_zip, sizeof valid_zip, tmp, "valid.zip");
    join_path(link_zip, sizeof link_zip, tmp, "valid-link.zip");
    CHECK(symlink(valid_zip, link_zip) == 0);
    join_path(staging, sizeof staging, tmp, "stage-symlink-zip");
    CHECK(pkg_unpack(link_zip, staging, version, sizeof version, NULL, why, sizeof why) == -1);
    CHECK(why[0] != '\0');
    CHECK(version[0] == '\0');
    CHECK(!path_exists(staging));
}

int main(void)
{
    char tmp[] = "/tmp/dcord-pkg-test-XXXXXX";
    CHECK(mkdtemp(tmp) != NULL);

    test_find(tmp);
    test_unpack(tmp);

    rm_rf(tmp);
    printf("test_pkg: ok\n");
    return 0;
}
