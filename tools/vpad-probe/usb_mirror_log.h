// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

// Every open verifies the descriptor before truncation or stdio attachment.
// O_NONBLOCK also prevents a substituted FIFO from blocking before fstat.
static inline FILE *usb_mirror_open(const char *path, uint64_t limit, uint64_t *bytes)
{
    char rotated[512];
    int length = snprintf(rotated, sizeof rotated, "%s.1", path);
    if (length < 0 || length >= (int)sizeof rotated)
        return NULL;
    for (int attempt = 0; attempt < 2; ++attempt) {
        int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0)
            return NULL;
        struct stat st;
        if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0) {
            close(fd);
            return NULL;
        }
        if ((uint64_t)st.st_size >= limit) {
            // Trim only the verified inode, never a path that may now be a link.
            int failed = attempt || ((uint64_t)st.st_size > limit && ftruncate(fd, (off_t)limit));
            if (close(fd))
                failed = 1;
            if (failed || rename(path, rotated))
                return NULL;
            continue;
        }
        FILE *file = fdopen(fd, "a");
        if (!file) {
            close(fd);
            return NULL;
        }
        *bytes = (uint64_t)st.st_size;
        return file;
    }
    return NULL;
}
