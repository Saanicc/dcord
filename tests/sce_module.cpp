// SPDX-License-Identifier: AGPL-3.0-or-later
// Host regression for R12-2 (app/src/platform/ps5/sce_module.cpp):
// bounded connect/send/recv deadline, response size cap, and snprintf truncation check.
#include "../app/src/platform/ps5/sce_module.cpp"

#include <cassert>
#include <cstring>
#include <thread>

static int make_listener(std::uint16_t &port_out)
{
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    assert(srv >= 0);
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(srv, reinterpret_cast<sockaddr *>(&addr), sizeof addr) == 0);
    socklen_t alen = sizeof addr;
    assert(getsockname(srv, reinterpret_cast<sockaddr *>(&addr), &alen) == 0);
    assert(listen(srv, 4) == 0);
    port_out = ntohs(addr.sin_port);
    return srv;
}

int main()
{
    const std::string key(64, 'b');

    // 1. Valid reply returns parsed address.
    {
        std::uint16_t port = 0;
        int srv = make_listener(port);
        std::thread t([&] {
            int c = accept(srv, nullptr, nullptr);
            assert(c >= 0);
            char req[512];
            (void)recv(c, req, sizeof req, 0);
            const char *resp = "HTTP/1.0 200 OK\r\nContent-Type: application/json\r\n\r\n{\"addr\":305419896}";
            (void)send(c, resp, std::strlen(resp), 0);
            close(c);
        });
        assert(hui::ps5::core_dlsym_at(port, "libSceAudioIn.sprx", "sceAudioInOpen", key, 1000) == 305419896u);
        t.join();
        close(srv);
    }

    // 2. Slow trickling reply must abort at the overall monotonic deadline (not reset per recv).
    {
        std::uint16_t port = 0;
        int srv = make_listener(port);
        std::thread t([&] {
            int c = accept(srv, nullptr, nullptr);
            assert(c >= 0);
            char req[512];
            (void)recv(c, req, sizeof req, 0);
            const char *resp = "HTTP/1.0 200 OK\r\n\r\n{\"addr\":123456}";
            for (const char *p = resp; *p; ++p) {
                if (send(c, p, 1, MSG_NOSIGNAL) <= 0)
                    break;
                usleep(40000);
            }
            close(c);
        });
        const std::int64_t began = hui::ps5::mono_ms();
        const std::uintptr_t addr =
            hui::ps5::core_dlsym_at(port, "libSceAudioIn.sprx", "sceAudioInOpen", key, 140);
        const std::int64_t elapsed = hui::ps5::mono_ms() - began;
        assert(addr == 0 && elapsed >= 120 && elapsed < 1000);
        t.join();
        close(srv);
    }

    // 3. Oversized reply (> kDlsymReplyMax) must be rejected without unbounded accumulation.
    {
        std::uint16_t port = 0;
        int srv = make_listener(port);
        std::thread t([&] {
            int c = accept(srv, nullptr, nullptr);
            assert(c >= 0);
            char req[512];
            (void)recv(c, req, sizeof req, 0);
            std::string flood = "HTTP/1.0 200 OK\r\n\r\n";
            flood.append(8192, 'x');
            flood.append("{\"addr\":999}");
            (void)send(c, flood.data(), flood.size(), MSG_NOSIGNAL);
            close(c);
        });
        assert(hui::ps5::core_dlsym_at(port, "libSceAudioIn.sprx", "sceAudioInOpen", key, 1000) == 0);
        t.join();
        close(srv);
    }

    // 4. Oversized lib/sym that would truncate snprintf returns 0 cleanly.
    {
        const std::string huge(600, 'x');
        assert(hui::ps5::core_dlsym_at(1, huge.c_str(), "sceFoo", key, 500) == 0);
    }

    std::puts("sce_module: bounded dlsym deadline, reply cap, and truncation checks passed");
    return 0;
}
