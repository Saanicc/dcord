// ps5-discord - Loading system modules and finding their functions in a native title.
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "platform/ps5/sce_module.hpp"

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <string>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

namespace hui::ps5
{

namespace
{

constexpr std::size_t kDlsymReplyMax = 4096;

std::int64_t mono_ms()
{
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return static_cast<std::int64_t>(t.tv_sec) * 1000 + t.tv_nsec / 1000000;
}

std::uintptr_t core_dlsym_at(std::uint16_t port, const char *lib, const char *sym,
                             const std::string &key, int timeout_ms)
{
    if (!lib || !sym || timeout_ms <= 0)
        return 0;
    char buf[512];
    const int n = std::snprintf(buf, sizeof buf,
                                "GET /api/dlsym?pid=%d&lib=%s&sym=%s HTTP/1.0\r\n"
                                "X-Discord-Native: 1\r\nX-Core-Key: %s\r\n\r\n",
                                static_cast<int>(getpid()), lib, sym, key.c_str());
    if (n <= 0 || static_cast<std::size_t>(n) >= sizeof buf)
        return 0;
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return 0;
    timeval timeout{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
    // Best effort only: O_NONBLOCK from fcntl does not take on the console (see link_run).
    // Every call below polls first and passes MSG_DONTWAIT, so a blocking socket still
    // honours the deadline; loopback connect answers at once.
    const int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0)
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    sockaddr_in to{};
#ifdef __FreeBSD__
    to.sin_len = sizeof to;
#endif
    to.sin_family = AF_INET;
    to.sin_port = htons(port);
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    const std::int64_t deadline = mono_ms() + timeout_ms;
    bool ok = connect(fd, reinterpret_cast<sockaddr *>(&to), sizeof to) == 0;
    if (!ok && errno == EINPROGRESS)
    {
        for (;;)
        {
            const std::int64_t rem = deadline - mono_ms();
            if (rem <= 0)
                break;
            pollfd p{fd, POLLOUT, 0};
            const int pr = poll(&p, 1, static_cast<int>(rem));
            if (pr < 0)
            {
                if (errno == EINTR)
                    continue;
                break;
            }
            if (pr == 0)
                break;
            int err = 0;
            socklen_t elen = sizeof err;
            ok = getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) == 0 && err == 0;
            break;
        }
    }
    std::size_t sent = 0;
    while (ok && sent < static_cast<std::size_t>(n))
    {
        const std::int64_t rem = deadline - mono_ms();
        if (rem <= 0)
        {
            ok = false;
            break;
        }
        pollfd p{fd, POLLOUT, 0};
        const int pr = poll(&p, 1, static_cast<int>(rem));
        if (pr < 0)
        {
            if (errno == EINTR)
                continue;
            ok = false;
            break;
        }
        if (pr == 0)
        {
            ok = false;
            break;
        }
        const ssize_t w = send(fd, buf + sent, static_cast<std::size_t>(n) - sent, MSG_DONTWAIT);
        if (w > 0)
        {
            sent += static_cast<std::size_t>(w);
            continue;
        }
        if (w < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
            continue;
        ok = false;
    }
    std::string raw;
    while (ok)
    {
        const std::int64_t rem = deadline - mono_ms();
        if (rem <= 0)
        {
            ok = false;
            break;
        }
        pollfd p{fd, POLLIN, 0};
        const int pr = poll(&p, 1, static_cast<int>(rem));
        if (pr < 0)
        {
            if (errno == EINTR)
                continue;
            ok = false;
            break;
        }
        if (pr == 0)
        {
            ok = false;
            break;
        }
        const ssize_t r = recv(fd, buf, sizeof buf, MSG_DONTWAIT);
        if (r == 0)
            break;
        if (r < 0)
        {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                continue;
            ok = false;
            break;
        }
        if (static_cast<std::size_t>(r) > kDlsymReplyMax - raw.size())
        {
            ok = false;
            break;
        }
        raw.append(buf, static_cast<std::size_t>(r));
    }
    close(fd);
    if (!ok)
        return 0;
    const std::size_t at = raw.find("\"addr\":");
    return at == std::string::npos ? 0 : std::strtoull(raw.c_str() + at + 7, nullptr, 10);
}

} // namespace

std::uintptr_t core_dlsym(const char *lib, const char *sym)
{
    return core_dlsym_at(9041, lib, sym, core_key(), 3000);
}

} // namespace hui::ps5
