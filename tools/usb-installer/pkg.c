// SPDX-License-Identifier: AGPL-3.0-or-later
// USB installer package discovery, validation and unpacking (pkg.h).
#if !defined(_POSIX_C_SOURCE) && !defined(_GNU_SOURCE) && !defined(__PROSPERO__)
#define _POSIX_C_SOURCE 200809L
#endif

#include "pkg.h"
#include "../../src/update_zip.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cJSON.h>

#define PKG_MAX_ZIP_BYTES (512ULL * 1024ULL * 1024ULL)
#define PKG_MAX_UNPACKED (1ULL << 30)
#define PKG_MAX_ENTRIES 4096u
#define PKG_MAX_CD_BYTES (8u << 20)
#define PKG_MAX_PARAM_BYTES (256u * 1024u)
#define PKG_MAX_VERSION_FILE_BYTES 4096u
#define PKG_MAX_VERSION_LEN 63u
#define PKG_MAX_REMOVE_DEPTH 32

#ifdef PKG_USB_ROOTS
static const char *const default_usb_roots[] = PKG_USB_ROOTS;
#else
static const char *const default_usb_roots[] = {
    "/mnt/usb0", "/mnt/usb1", "/mnt/usb2", "/mnt/usb3",
    "/mnt/usb4", "/mnt/usb5", "/mnt/usb6", "/mnt/usb7",
    NULL,
};
#endif

static const char *const *usb_roots = default_usb_roots;

#ifndef __PROSPERO__
// Host-test hook (intentionally not declared in pkg.h). Passing NULL restores defaults.
void pkg_set_usb_roots_for_test(const char *const *roots)
{
    usb_roots = roots ? roots : default_usb_roots;
}
#endif

static void set_why(char *why, size_t cap, const char *msg)
{
    if (why && cap)
        snprintf(why, cap, "%s", msg ? msg : "");
}

static int fail(char *why, size_t cap, const char *msg)
{
    set_why(why, cap, msg);
    return -1;
}

static unsigned rd_u16(const unsigned char *p)
{
    return (unsigned)p[0] | ((unsigned)p[1] << 8);
}

static uint32_t rd_u32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int has_zip_ext(const char *name)
{
    size_t n = strlen(name);
    if (n < 4)
        return 0;
    const char *s = name + n - 4;
    return s[0] == '.' && tolower((unsigned char)s[1]) == 'z' &&
           tolower((unsigned char)s[2]) == 'i' && tolower((unsigned char)s[3]) == 'p';
}

static int join_subpath(char *out, size_t cap, const char *base, const char *rel,
                        char *why, size_t why_cap)
{
    int n = snprintf(out, cap, "%s/%s", base, rel);
    if (n <= 0 || (size_t)n >= cap)
        return fail(why, why_cap, "Staging path too long");
    return 0;
}

// Opens path without following symlinks, validates regular file type and zip size
// bounds on the descriptor, and returns a FILE* bound to that descriptor.
static FILE *open_zip_file(const char *path, uint64_t *size_out, const char **err_out)
{
    const char *err = "Zip file missing or not a regular file";
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))
        goto fail;
    if (st.st_size < 22 || (uint64_t)st.st_size > PKG_MAX_ZIP_BYTES) {
        err = "Zip file size out of bounds";
        goto fail;
    }
    FILE *f = fdopen(fd, "rb");
    if (!f) {
        err = "Out of memory";
        goto fail;
    }
    if (size_out)
        *size_out = (uint64_t)st.st_size;
    return f;
fail:
    if (fd >= 0)
        close(fd);
    if (err_out)
        *err_out = err;
    return NULL;
}

// Checks whether path is a regular, bounded .zip whose central directory contains only
// entries under PPSA99072/ (at least one entry; directories allowed).
static int is_dcord_zip(const char *path)
{
    uint64_t file_size = 0;
    FILE *f = open_zip_file(path, &file_size, NULL);
    if (!f)
        return 0;

    unsigned char end[22];
    if (fseeko(f, -22, SEEK_END) != 0 || fread(end, 1, sizeof end, f) != sizeof end ||
        rd_u32(end) != 0x06054b50u) {
        fclose(f);
        return 0;
    }

    unsigned disk = rd_u16(end + 4);
    unsigned cd_disk = rd_u16(end + 6);
    unsigned disk_entries = rd_u16(end + 8);
    unsigned count = rd_u16(end + 10);
    uint32_t cd_size = rd_u32(end + 12);
    uint32_t cd_at = rd_u32(end + 16);
    unsigned comment_len = rd_u16(end + 20);

    if (disk != 0 || cd_disk != 0 || disk_entries != count || comment_len != 0 ||
        count == 0 || count > PKG_MAX_ENTRIES || cd_size == 0 || cd_size > PKG_MAX_CD_BYTES ||
        (uint64_t)cd_at > file_size - 22 || (uint64_t)cd_size > file_size - 22 - (uint64_t)cd_at) {
        fclose(f);
        return 0;
    }

    unsigned char *cd = malloc(cd_size);
    if (!cd) {
        fclose(f);
        return 0;
    }
    if (fseeko(f, (off_t)cd_at, SEEK_SET) != 0 || fread(cd, 1, cd_size, f) != cd_size) {
        free(cd);
        fclose(f);
        return 0;
    }
    fclose(f);

    static const char prefix[] = PKG_TITLE "/";
    const size_t prefix_len = sizeof prefix - 1;
    size_t at = 0;
    int ok = 1;
    for (unsigned i = 0; i < count; i++) {
        if (at + 46 > cd_size) {
            ok = 0;
            break;
        }
        const unsigned char *e = cd + at;
        if (rd_u32(e) != 0x02014b50u) {
            ok = 0;
            break;
        }
        size_t name_len = rd_u16(e + 28);
        size_t extra_len = rd_u16(e + 30);
        size_t cmt_len = rd_u16(e + 32);
        if (name_len < prefix_len || name_len > 1024 ||
            46 + name_len + extra_len + cmt_len > cd_size - at) {
            ok = 0;
            break;
        }
        const unsigned char *name = e + 46;
        if (memchr(name, 0, name_len) != NULL || memcmp(name, prefix, prefix_len) != 0) {
            ok = 0;
            break;
        }
        at += 46 + name_len + extra_len + cmt_len;
    }
    if (at != cd_size)
        ok = 0;

    free(cd);
    return ok;
}

int pkg_find(char *out, size_t cap, char *why, size_t why_cap)
{
    if (out && cap)
        out[0] = '\0';
    set_why(why, why_cap, "");
    if (!out || cap == 0)
        return fail(why, why_cap, "Output path buffer too small");

    char match[1024] = "";
    unsigned found = 0;

    for (size_t i = 0; usb_roots && usb_roots[i]; i++) {
        const char *root = usb_roots[i];
        size_t rlen = strlen(root);
        while (rlen > 1 && root[rlen - 1] == '/')
            rlen--;
        if (rlen >= 1024)
            continue;

        DIR *d = opendir(root);
        if (!d)
            continue;

        for (struct dirent *e; (e = readdir(d)) != NULL;) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
                continue;
            if (!has_zip_ext(e->d_name))
                continue;

            char path[1024];
            int n = (rlen == 1 && root[0] == '/')
                        ? snprintf(path, sizeof path, "/%s", e->d_name)
                        : snprintf(path, sizeof path, "%.*s/%s", (int)rlen, root, e->d_name);
            if (n < 0 || (size_t)n >= sizeof path)
                continue;
            if (!is_dcord_zip(path))
                continue;

            found++;
            if (found == 1) {
                memcpy(match, path, (size_t)n + 1);
            } else {
                closedir(d);
                return fail(why, why_cap, "Several Dcord zips on USB: keep one");
            }
        }
        closedir(d);
    }

    if (found == 0)
        return fail(why, why_cap, "No Dcord zip in the root of a USB drive");

    size_t len = strlen(match);
    if (len >= cap)
        return fail(why, why_cap, "Zip path too long");
    memcpy(out, match, len + 1);
    return 0;
}

// Descriptor-anchored recursive removal: never follows symlinks.
static void remove_children_fd(int fd, int depth)
{
    DIR *d = fdopendir(fd);
    if (!d) {
        close(fd);
        return;
    }
    int dfd = dirfd(d);
    for (struct dirent *e; (e = readdir(d)) != NULL;) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        struct stat st;
        if (fstatat(dfd, e->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0)
            continue;
        if (S_ISDIR(st.st_mode)) {
            if (depth < PKG_MAX_REMOVE_DEPTH) {
                int cfd = openat(dfd, e->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
                if (cfd >= 0)
                    remove_children_fd(cfd, depth + 1);
            }
            (void)unlinkat(dfd, e->d_name, AT_REMOVEDIR);
        } else {
            (void)unlinkat(dfd, e->d_name, 0);
        }
    }
    closedir(d);
}

static void remove_tree(const char *path)
{
    struct stat st;
    if (lstat(path, &st) != 0)
        return;
    if (!S_ISDIR(st.st_mode)) {
        (void)unlink(path);
        return;
    }
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (fd >= 0)
        remove_children_fd(fd, 0);
    (void)rmdir(path);
}

static ssize_t read_bounded(int fd, void *buf, size_t cap)
{
    unsigned char *p = buf;
    size_t got = 0;
    while (got < cap) {
        ssize_t r = read(fd, p + got, cap - got);
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0)
            return -1;
        if (r == 0)
            break;
        got += (size_t)r;
    }
    return (ssize_t)got;
}

static int open_staged_file(const char *app_root, const char *rel, off_t min_bytes,
                            uint64_t max_bytes, uint64_t *size_out, char *why, size_t why_cap)
{
    char path[1200];
    if (join_subpath(path, sizeof path, app_root, rel, why, why_cap) != 0)
        return -1;

    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        if (why && why_cap)
            snprintf(why, why_cap, "%s " PKG_TITLE "/%s",
                     errno == ENOENT ? "Missing" : "Invalid", rel);
        return -1;
    }

    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < min_bytes ||
        (max_bytes && (uint64_t)st.st_size > max_bytes)) {
        close(fd);
        if (why && why_cap)
            snprintf(why, why_cap, "Invalid " PKG_TITLE "/%s", rel);
        return -1;
    }

    if (size_out)
        *size_out = (uint64_t)st.st_size;
    return fd;
}

// cJSON stores decoded strings as NUL-terminated char* without a length field, so a
// \u0000 escape truncates strcmp(). In valid JSON without raw NUL bytes, \u0000 is
// the only escape that decodes to a NUL byte; reject it in any JSON string.
static int json_has_escaped_nul(const char *s, size_t len)
{
    int in_str = 0;
    for (size_t i = 0; i < len; i++) {
        if (!in_str) {
            if (s[i] == '"')
                in_str = 1;
            continue;
        }
        if (s[i] == '"') {
            in_str = 0;
        } else if (s[i] == '\\') {
            if (i + 5 < len && s[i + 1] == 'u' &&
                s[i + 2] == '0' && s[i + 3] == '0' &&
                s[i + 4] == '0' && s[i + 5] == '0')
                return 1;
            i++;
        }
    }
    return 0;
}

static int verify_eboot(const char *app_root, char *why, size_t why_cap)
{
    int fd = open_staged_file(app_root, "eboot.bin", 1, 0, NULL, why, why_cap);
    if (fd < 0)
        return -1;
    close(fd);
    return 0;
}

static int verify_param_json(const char *app_root, char *why, size_t why_cap)
{
    uint64_t fsize = 0;
    int fd = open_staged_file(app_root, "sce_sys/param.json", 1, PKG_MAX_PARAM_BYTES,
                              &fsize, why, why_cap);
    if (fd < 0)
        return -1;

    size_t limit = (size_t)fsize;
    char *buf = malloc(limit + 2);
    if (!buf) {
        close(fd);
        return fail(why, why_cap, "Out of memory");
    }

    ssize_t got = read_bounded(fd, buf, limit + 1);
    close(fd);

    if (got <= 0 || (size_t)got > limit || memchr(buf, '\0', (size_t)got) != NULL ||
        json_has_escaped_nul(buf, (size_t)got)) {
        free(buf);
        return fail(why, why_cap, "Invalid " PKG_TITLE "/sce_sys/param.json");
    }
    buf[got] = '\0';

    cJSON *param = cJSON_ParseWithLengthOpts(buf, (size_t)got + 1, NULL, 1);
    free(buf);
    if (!cJSON_IsObject(param)) {
        cJSON_Delete(param);
        return fail(why, why_cap, "Invalid " PKG_TITLE "/sce_sys/param.json");
    }

    static const char expected_title[] = PKG_TITLE;
    const size_t expected_len = sizeof expected_title - 1;
    int found_title = 0;
    int title_bad = 0;
    for (const cJSON *item = param->child; item; item = item->next) {
        if (item->string && strcmp(item->string, "titleId") == 0) {
            if (!cJSON_IsString(item) || !item->valuestring ||
                strlen(item->valuestring) != expected_len ||
                memcmp(item->valuestring, expected_title, expected_len) != 0)
                title_bad = 1;
            else
                found_title = 1;
        }
    }
    cJSON_Delete(param);

    if (!found_title || title_bad)
        return fail(why, why_cap, "Wrong titleId in param.json");
    return 0;
}

static int read_version_txt(const char *app_root, char *version, size_t version_cap,
                            char *why, size_t why_cap)
{
    int fd = open_staged_file(app_root, "version.txt", 1, PKG_MAX_VERSION_FILE_BYTES,
                              NULL, why, why_cap);
    if (fd < 0)
        return -1;

    unsigned char raw[PKG_MAX_VERSION_LEN + 3];
    ssize_t got = read_bounded(fd, raw, sizeof raw);
    close(fd);
    if (got < 0)
        return fail(why, why_cap, "Cannot read " PKG_TITLE "/version.txt");

    size_t len = 0;
    while (len < (size_t)got && raw[len] != '\n' && raw[len] != '\r')
        len++;
    if (len == 0 || len > PKG_MAX_VERSION_LEN)
        return fail(why, why_cap, "Invalid " PKG_TITLE "/version.txt");
    for (size_t i = 0; i < len; i++) {
        if (raw[i] < 0x20 || raw[i] > 0x7e)
            return fail(why, why_cap, "Invalid " PKG_TITLE "/version.txt");
    }
    if (len >= version_cap)
        return fail(why, why_cap, "Version buffer too small");

    memcpy(version, raw, len);
    version[len] = '\0';
    return 0;
}

static int verify_dcord_elf(const char *app_root, char *why, size_t why_cap)
{
    int fd = open_staged_file(app_root, "assets/dcord.elf", 4, 0, NULL, why, why_cap);
    if (fd < 0)
        return -1;

    unsigned char magic[4];
    ssize_t got = read_bounded(fd, magic, sizeof magic);
    close(fd);

    if (got != (ssize_t)sizeof magic || magic[0] != 0x7fu || magic[1] != 'E' ||
        magic[2] != 'L' || magic[3] != 'F')
        return fail(why, why_cap, "Invalid " PKG_TITLE "/assets/dcord.elf");
    return 0;
}

int pkg_unpack(const char *zip, const char *staging, char *version, size_t version_cap,
               void (*progress)(uint64_t done, uint64_t total), char *why, size_t why_cap)
{
    if (version && version_cap)
        version[0] = '\0';
    set_why(why, why_cap, "");

    if (!zip || !zip[0] || !staging || !staging[0] || !version || version_cap == 0)
        return fail(why, why_cap, "Invalid package arguments");

    size_t slen = strlen(staging);
    while (slen > 1 && staging[slen - 1] == '/')
        slen--;
    if (slen >= 1024)
        return fail(why, why_cap, "Staging path too long");

    char stage_root[1024];
    memcpy(stage_root, staging, slen);
    stage_root[slen] = '\0';

    if (mkdir(stage_root, 0777) != 0) {
        if (errno == EEXIST)
            return fail(why, why_cap, "Staging folder already exists");
        return fail(why, why_cap, "Cannot create staging folder");
    }

    const char *zip_err = NULL;
    FILE *zf = open_zip_file(zip, NULL, &zip_err);
    if (!zf) {
        remove_tree(stage_root);
        return fail(why, why_cap, zip_err);
    }

    char app_root[1100];
    if (join_subpath(app_root, sizeof app_root, stage_root, PKG_TITLE, why, why_cap) != 0 ||
        mkdir(app_root, 0777) != 0) {
        fclose(zf);
        remove_tree(stage_root);
        return fail(why, why_cap, "Cannot create staging folder");
    }

    char uz_why[128] = "";
    int uz_rc = update_unzip_file(zf, app_root, PKG_MAX_UNPACKED, progress, uz_why, sizeof uz_why);
    fclose(zf);
    if (uz_rc != 0) {
        remove_tree(stage_root);
        return fail(why, why_cap, uz_why[0] ? uz_why : "Cannot unpack zip");
    }

    if (verify_eboot(app_root, why, why_cap) != 0 ||
        verify_param_json(app_root, why, why_cap) != 0 ||
        read_version_txt(app_root, version, version_cap, why, why_cap) != 0 ||
        verify_dcord_elf(app_root, why, why_cap) != 0) {
        version[0] = '\0';
        remove_tree(stage_root);
        return -1;
    }

    return 0;
}
