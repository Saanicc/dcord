// SPDX-License-Identifier: AGPL-3.0-or-later
// The release zip: stored or deflated entries, one PPSA99072/ folder, bounded and checked.
#if !defined(_POSIX_C_SOURCE) && !defined(_GNU_SOURCE) && !defined(__PROSPERO__)
#define _POSIX_C_SOURCE 200809L
#endif

#include "update_zip.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <zlib.h>

static unsigned u16(const unsigned char *p)
{
    return p[0] | p[1] << 8;
}

static uint32_t u32(const unsigned char *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static int fail(char *why, size_t cap, const char *what)
{
    snprintf(why, cap, "%s", what);
    return -1;
}

// A path inside PPSA99072/: no "..", no empty part, no backslash, at most 16 deep (the
// folder walks recurse once a level on the update thread's stack); "" for the folder itself.
static const char *inside(const char *name)
{
    if (strncmp(name, "PPSA99072/", 10) != 0 || strchr(name, '\\'))
        return NULL;
    const char *rest = name + 10;
    int depth = 0;
    for (const char *p = rest; *p; depth++) {
        size_t n = strcspn(p, "/");
        if (n == 0 || (n == 1 && p[0] == '.') || (n == 2 && p[0] == '.' && p[1] == '.') || depth == 16)
            return NULL;
        p += n + (p[n] == '/');
    }
    return rest;
}

static int make_dirs(char *path) // every parent of path
{
    for (char *p = strchr(path + 1, '/'); p; p = strchr(p + 1, '/')) {
        *p = 0;
        int r = mkdir(path, 0777);
        *p = '/';
        if (r != 0 && errno != EEXIST)
            return -1;
    }
    return 0;
}

// One entry's data (csize bytes at f's position) to out: stored as is, or deflated (raw
// deflate, as zip writes it). buf: 2 MiB, half for each side. 0 on success.
static int unpack(FILE *f, int out, unsigned method, uint32_t csize, uint32_t usize, unsigned char *buf,
                  uLong *sum, uint64_t *wrote)
{
    const size_t half = 1u << 20;
    z_stream z = {0};
    if (method == 8 && inflateInit2(&z, -MAX_WBITS) != Z_OK)
        return -1;
    int r = 0, zr = Z_OK;
    for (uint32_t left = csize; !r && (left || (method == 8 && zr != Z_STREAM_END));) {
        size_t n = left < half ? left : half;
        if (n && fread(buf, 1, n, f) != n) {
            r = -1;
            break;
        }
        left -= (uint32_t)n;
        if (method == 0) {
            r = write(out, buf, n) == (ssize_t)n ? 0 : -1;
            *sum = crc32(*sum, buf, (uInt)n);
            *wrote += n;
            continue;
        }
        z.next_in = buf, z.avail_in = (uInt)n;
        do { // all the output this input gives
            z.next_out = buf + half, z.avail_out = (uInt)half;
            zr = inflate(&z, Z_NO_FLUSH);
            size_t got = half - z.avail_out;
            if ((zr != Z_OK && zr != Z_STREAM_END && zr != Z_BUF_ERROR) || (*wrote += got) > usize ||
                write(out, buf + half, got) != (ssize_t)got)
                r = -1;
            *sum = crc32(*sum, buf + half, (uInt)got);
        } while (!r && z.avail_out == 0 && zr != Z_STREAM_END);
        if (!r && !left && zr != Z_STREAM_END)
            r = -1; // the input ended before the stream did
    }
    if (method == 8)
        inflateEnd(&z);
    return r;
}

int update_unzip_file(FILE *f, const char *dir, uint64_t max_total, void (*progress)(uint64_t done, uint64_t total),
                      char *why, size_t cap)
{
    if (!f)
        return fail(why, cap, "no archive");
    // The end record sits in the last 22 bytes (the release zip has no comment).
    unsigned char end[22];
    if (fseeko(f, -22, SEEK_END) != 0 || fread(end, 1, 22, f) != 22 || u32(end) != 0x06054b50)
        return fail(why, cap, "not a release zip");
    unsigned count = u16(end + 10);
    uint32_t cd_size = u32(end + 12), cd_at = u32(end + 16);
    unsigned char *cd = count && count <= 4096 && cd_size <= (8u << 20) ? malloc(cd_size) : NULL;
    if (!cd || fseeko(f, cd_at, SEEK_SET) != 0 || fread(cd, 1, cd_size, f) != cd_size) {
        free(cd);
        return fail(why, cap, "bad zip directory");
    }
    uint64_t all = 0, unpacked = 0; // for progress: the sizes the directory states
    for (size_t at = 0, i = 0; i < count && at + 46 <= cd_size && u32(cd + at) == 0x02014b50; i++) {
        all += u32(cd + at + 24);
        at += 46 + u16(cd + at + 28) + u16(cd + at + 30) + u16(cd + at + 32);
    }
    char **seen = calloc(count, sizeof *seen);
    int r = seen ? 0 : fail(why, cap, "out of memory");
    uint64_t total = 0;
    unsigned char *buf = malloc(2u << 20);
    if (!buf && !r)
        r = fail(why, cap, "out of memory");
    size_t at = 0;
    for (unsigned i = 0; i < count && !r; i++) {
        const unsigned char *e = cd + at;
        if (at + 46 > cd_size || u32(e) != 0x02014b50) {
            r = fail(why, cap, "bad zip entry");
            break;
        }
        unsigned method = u16(e + 10), name_len = u16(e + 28);
        uint32_t crc = u32(e + 16), csize = u32(e + 20), usize = u32(e + 24), local = u32(e + 42);
        if (at + 46 + name_len > cd_size || name_len == 0 || name_len > 1024) {
            r = fail(why, cap, "bad zip entry");
            break;
        }
        char name[1025];
        memcpy(name, e + 46, name_len);
        name[name_len] = 0;
        at += 46 + name_len + u16(e + 30) + u16(e + 32);
        const char *rest = inside(name);
        if (!rest || memchr(name, 0, name_len) || (method != 0 && method != 8) || (method == 0 && csize != usize) ||
            csize == 0xffffffffu || usize == 0xffffffffu ||
            local == 0xffffffffu) {
            r = fail(why, cap, "zip entry not allowed");
            break;
        }
        for (unsigned k = 0; k < i && !r; k++)
            if (strcmp(seen[k], name) == 0)
                r = fail(why, cap, "zip entry twice");
        if (r || !(seen[i] = strdup(name)) || (total += usize) > max_total) {
            r = r ? r : fail(why, cap, "zip too big");
            break;
        }
        char path[1400];
        snprintf(path, sizeof path, "%s/%s", dir, rest);
        if (make_dirs(path) != 0) {
            r = fail(why, cap, "cannot write");
            break;
        }
        if (!*rest || name[name_len - 1] == '/') {
            struct stat st;
            if (usize || (mkdir(path, 0777) != 0 && errno != EEXIST) ||
                lstat(path, &st) != 0 || !S_ISDIR(st.st_mode))
                r = fail(why, cap, "cannot write");
            continue;
        }
        unsigned char lh[30];
        if (fseeko(f, local, SEEK_SET) != 0 || fread(lh, 1, 30, f) != 30 || u32(lh) != 0x04034b50 ||
            fseeko(f, (off_t)local + 30 + u16(lh + 26) + u16(lh + 28), SEEK_SET) != 0) {
            r = fail(why, cap, "bad zip entry");
            break;
        }
        int out = open(path, O_WRONLY | O_CREAT | O_EXCL, 0777);
        uLong sum = crc32(0, Z_NULL, 0);
        uint64_t wrote = 0;
        r = out >= 0 ? unpack(f, out, method, csize, usize, buf, &sum, &wrote) : r;
        if (r)
            fail(why, cap, "cannot unpack");
        if (out < 0 || (!r && (sum != crc || wrote != usize || fsync(out) != 0)))
            r = fail(why, cap, out < 0 ? "cannot write" : "zip entry damaged");
        if (out >= 0)
            close(out);
        if (!r && progress)
            progress(unpacked += usize, all);
    }
    for (unsigned k = 0; seen && k < count; k++)
        free(seen[k]);
    free(seen);
    free(buf);
    free(cd);
    return r;
}

int update_unzip(const char *zip_path, const char *dir, uint64_t max_total, void (*progress)(uint64_t done, uint64_t total),
                 char *why, size_t cap)
{
    FILE *f = fopen(zip_path, "rb");
    if (!f)
        return fail(why, cap, "no archive");
    int r = update_unzip_file(f, dir, max_total, progress, why, cap);
    fclose(f);
    return r;
}
