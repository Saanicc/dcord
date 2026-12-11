// SPDX-License-Identifier: AGPL-3.0-or-later
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// Only the updater's filesystem boundary is replaced. Central/local directory,
// path, compression, CRC, size and duplicate-entry checks remain production code.
// No path supplied by a fuzzer reaches the filesystem, even on parser failure.
static const uint8_t *archive_data;
static size_t archive_size;
typedef struct { const uint8_t *data; size_t size; off64_t position; } archive_stream;
typedef struct { char *path; int directory; } memory_entry;
static memory_entry *entries;
static size_t entry_count, entry_capacity;
static volatile uint8_t consumed;

static ssize_t archive_read(void *cookie, char *out, size_t size)
{
    archive_stream *stream = cookie;
    if ((uint64_t)stream->position >= stream->size) return 0;
    size_t available = stream->size - (size_t)stream->position;
    if (size > available) size = available;
    memcpy(out, stream->data + (size_t)stream->position, size);
    stream->position += (off64_t)size;
    return (ssize_t)size;
}
static int archive_seek(void *cookie, off64_t *offset, int whence)
{
    archive_stream *stream = cookie;
    off64_t base;
    switch (whence) {
    case SEEK_SET: base = 0; break;
    case SEEK_CUR: base = stream->position; break;
    case SEEK_END: base = (off64_t)stream->size; break;
    default: errno = EINVAL; return -1;
    }
    if (*offset < -base) { errno = EINVAL; return -1; }
    if (*offset > INT64_MAX - base) { errno = EOVERFLOW; return -1; }
    stream->position = base + *offset;
    *offset = stream->position;
    return 0;
}
static int archive_close(void *cookie)
{
    free(cookie);
    return 0;
}
static FILE *memory_fopen(const char *path, const char *mode)
{
    assert(!strcmp(path, "archive") && !strcmp(mode, "rb"));
    archive_stream *stream = malloc(sizeof *stream);
    if (!stream) abort();
    *stream = (archive_stream){archive_data, archive_size, 0};
    cookie_io_functions_t callbacks = {
        .read = archive_read, .seek = archive_seek, .close = archive_close
    };
    FILE *file = fopencookie(stream, mode, callbacks);
    if (!file) free(stream);
    return file;
}
static char *memory_path(const char *path)
{
    char *copy = strdup(path);
    if (!copy) abort();
    size_t n = strlen(copy);
    while (n && copy[n - 1] == '/') copy[--n] = 0;
    return copy;
}
static memory_entry *memory_find(const char *path)
{
    for (size_t i = 0; i < entry_count; ++i)
        if (!strcmp(entries[i].path, path)) return &entries[i];
    return NULL;
}
static void memory_add(char *path, int directory)
{
    if (entry_count == entry_capacity) {
        size_t capacity = entry_capacity ? entry_capacity * 2 : 16;
        memory_entry *grown = realloc(entries, capacity * sizeof *entries);
        if (!grown) abort();
        entries = grown;
        entry_capacity = capacity;
    }
    entries[entry_count++] = (memory_entry){path, directory};
}
static int memory_parent(char *path)
{
    // Check every ancestor, so a file anywhere in the path gives ENOTDIR.
    for (char *p = strchr(path, '/'); p; p = strchr(p + 1, '/')) {
        *p = 0;
        memory_entry *parent = memory_find(path);
        *p = '/';
        if (!parent) { errno = ENOENT; return -1; }
        if (!parent->directory) { errno = ENOTDIR; return -1; }
    }
    return 0;
}
static int memory_mkdir(const char *path, mode_t mode)
{
    (void)mode;
    char *copy = memory_path(path);
    if (memory_parent(copy)) { free(copy); return -1; }
    memory_entry *entry = memory_find(copy);
    if (entry) {
        int trailing_slash = path[0] && path[strlen(path) - 1] == '/';
        errno = !entry->directory && trailing_slash ? ENOTDIR : EEXIST;
        free(copy);
        return -1;
    }
    memory_add(copy, 1);
    return 0;
}
static int memory_open(const char *path, int flags, ...)
{
    assert(flags == (O_WRONLY | O_CREAT | O_EXCL));
    char *copy = memory_path(path);
    if (memory_parent(copy)) { free(copy); return -1; }
    if (memory_find(copy)) { free(copy); errno = EEXIST; return -1; }
    if (path[0] && path[strlen(path) - 1] == '/') {
        free(copy); errno = EISDIR; return -1;
    }
    memory_add(copy, 0);
    return 123;
}
static ssize_t memory_write(int fd, const void *data, size_t n)
{
    assert(fd == 123);
    const uint8_t *p = data;
    for (size_t i = 0; i < n; ++i) consumed ^= p[i];
    return (ssize_t)n;
}
static int memory_sync_close(int fd)
{
    assert(fd == 123);
    return 0;
}
#define fopen memory_fopen
#define mkdir memory_mkdir
#define open memory_open
#define write memory_write
#define fsync memory_sync_close
#define close memory_sync_close
#include "../src/update_zip.c"
#undef fopen
#undef mkdir
#undef open
#undef write
#undef fsync
#undef close

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size > 65536) return 0;
    archive_data = data;
    archive_size = size;
    // Production extracts into an already-created output directory.
    memory_add(memory_path("output"), 1);
    consumed = 0;
    char why[128];
    (void)update_unzip("archive", "output", 1u << 20, NULL, why, sizeof why);
    for (size_t i = 0; i < entry_count; ++i) free(entries[i].path);
    free(entries);
    entries = NULL;
    entry_count = entry_capacity = 0;
    return 0;
}
