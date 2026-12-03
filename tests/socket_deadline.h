// SPDX-License-Identifier: AGPL-3.0-or-later
#ifndef TEST_SOCKET_DEADLINE_H
#define TEST_SOCKET_DEADLINE_H
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <sys/socket.h>
#include <time.h>
static inline int64_t test_socket_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static inline ssize_t test_recv_deadline(int fd, void *buffer, size_t count, int flags)
{
    if (flags & MSG_DONTWAIT) return recv(fd, buffer, count, flags);
    int64_t deadline = test_socket_ms() + 2000;
    size_t used = 0;
    do {
        int64_t left = deadline - test_socket_ms();
        if (left <= 0) { errno = ETIMEDOUT; return -1; }
        struct pollfd p = {.fd = fd, .events = POLLIN};
        int ready = poll(&p, 1, (int)left);
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0) { if (!ready) errno = ETIMEDOUT; return -1; }
        ssize_t n = recv(fd, (char *)buffer + used, count - used,
                         (flags & ~MSG_WAITALL) | MSG_DONTWAIT);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n < 0) return -1;
        if (!n) return (ssize_t)used;
        used += (size_t)n;
        if (!(flags & MSG_WAITALL)) break;
    } while (used < count);
    return (ssize_t)used;
}
#endif
