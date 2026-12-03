// SPDX-License-Identifier: AGPL-3.0-or-later
// Exercise start_core ELF size cap, nonblocking connect/send deadline cancellation
// within the 15 s startup budget (R10-4), and fallback candidate rotation/retention (R10-16).
#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>
#include "discord/model.hpp"
#include "discord/request.hpp"
#include "discord/core_connection.hpp"
#define private public
#include "discord/client.hpp"
#undef private
#include "platform/ps5/sce_module.hpp"

namespace hui::ps5
{
std::string fixture_core_key() { return std::string(64, 'a'); }
} // namespace hui::ps5

#define core_key fixture_core_key
#include "../app/src/discord/client.cpp"
#undef core_key

#include <cassert>
#include <cstdio>
#include <map>
#include <thread>
#include <condition_variable>
#include <unistd.h>

namespace hui::sys
{
void log(const char *, ...) {}
} // namespace hui::sys

namespace discord
{
std::size_t emoji_length(std::string_view, std::size_t) { return 0; }
bool render_lottie(const std::string &, int, FrameSheet &, int) { return false; }
bool decode_gif(const std::string &, FrameSheet &) { return false; }
} // namespace discord

extern "C"
{
stbi_uc *stbi_load_from_memory(stbi_uc const *, int, int *, int *, int *, int) { return nullptr; }
void stbi_image_free(void *) {}
}

namespace
{
struct FakeUploadOps
{
    std::int64_t now = 0;
    int connect_rc = 0;
    int connect_err = 0;
    int sock_err = 0;
    int poll_calls = 0;
    int connect_eintr = 0;
    int connect_stall_ms = 0;
    int send_calls = 0;
    std::size_t chunk_size = 4;
    int eagain_every = 0;
    int stall_after_send = -1; // >= 0: stall forever after this many send_nb calls
    int poll_step_ms = 100;
    bool poll_err_on_send = false;
    std::string received;

    std::int64_t now_ms() const { return now; }
    int connect_nb(int &err)
    {
        err = connect_err;
        return connect_rc;
    }
    int poll_out(std::int64_t remaining_ms, short &revents, int &err)
    {
        ++poll_calls;
        if (connect_eintr > 0)
        {
            --connect_eintr;
            err = EINTR;
            return -1;
        }
        if (connect_stall_ms > 0)
        {
            const std::int64_t step = std::min<std::int64_t>(remaining_ms, connect_stall_ms);
            now += step;
            connect_stall_ms -= static_cast<int>(step);
            if (step == remaining_ms)
            {
                revents = 0;
                return 0; // timed out
            }
        }
        if (stall_after_send >= 0 && send_calls >= stall_after_send)
        {
            now += remaining_ms;
            revents = 0;
            return 0; // stalled send timed out at deadline
        }
        now += std::min<std::int64_t>(remaining_ms, poll_step_ms);
        revents = poll_err_on_send && send_calls > 0 ? POLLERR : POLLOUT;
        err = 0;
        return 1;
    }
    int socket_error() const { return sock_err; }
    ssize_t send_nb(const char *p, std::size_t n, int &err)
    {
        ++send_calls;
        if (eagain_every > 0 && (send_calls % eagain_every) == 0)
        {
            err = EAGAIN;
            return -1;
        }
        const std::size_t take = std::min(n, chunk_size);
        received.append(p, take);
        err = 0;
        return static_cast<ssize_t>(take);
    }
};

std::mutex startup_mutex;
std::condition_variable startup_cv;
bool startup_entered = false, startup_release = false;
int startup_result = 0;

void test_startup_worker()
{
    {
        discord::CoreStartup worker;
        worker.start([] {
            std::unique_lock<std::mutex> lock(startup_mutex);
            startup_entered = true;
            startup_cv.notify_one();
            startup_cv.wait(lock, [] { return startup_release; });
            startup_result = 42;
        });
        {
            std::unique_lock<std::mutex> lock(startup_mutex);
            assert(startup_cv.wait_for(lock, std::chrono::seconds(3), [] { return startup_entered; }));
        }
        assert(worker.pending()); // caller returned while filesystem work is stalled
        {
            std::lock_guard<std::mutex> lock(startup_mutex);
            startup_release = true;
        }
        startup_cv.notify_one();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (worker.pending())
        {
            assert(std::chrono::steady_clock::now() < deadline);
            std::this_thread::yield();
        }
        assert(startup_result == 42); // acquire publishes worker-owned result
    } // owner joins completed worker
}

void test_elf_size_cap()
{
    static_assert(discord::kCoreElfMax == (64u << 20));
    static_assert(discord::kCoreUploadTimeoutMs == 10000);

    std::string out;
    // Empty file is rejected.
    {
        FILE *f = std::tmpfile();
        assert(f != nullptr);
        assert(!discord::read_bounded(f, 16, out));
        std::fclose(f);
    }
    // Exact cap accepted; cap + 1 rejected without exceeding the cap.
    {
        FILE *f = std::tmpfile();
        assert(f != nullptr);
        const std::string exact(16, 'x');
        assert(std::fwrite(exact.data(), 1, exact.size(), f) == exact.size());
        std::rewind(f);
        assert(discord::read_bounded(f, 16, out) && out == exact);
        assert(std::fputc('!', f) != EOF);
        std::rewind(f);
        assert(!discord::read_bounded(f, 16, out) && out.empty());
        std::fclose(f);
    }
    // Real 64 MiB + 1 byte sparse file is rejected against kCoreElfMax.
    {
        FILE *f = std::tmpfile();
        assert(f != nullptr);
        assert(ftruncate(fileno(f), static_cast<off_t>(discord::kCoreElfMax + 1)) == 0);
        std::rewind(f);
        assert(!discord::read_bounded(f, discord::kCoreElfMax, out) && out.empty());
        std::fclose(f);
    }
}

void test_upload_deadline()
{
    const std::string payload = "0123456789abcdef";

    for (int deadline : {200, 201}) {
        FakeUploadOps ops;
        ops.poll_step_ms = 100;
        const auto sent = discord::upload_core_bytes(payload.data(), 8, deadline, ops);
        assert(sent == (deadline == 200 ? 4u : 8u));
        assert(ops.send_calls == (deadline == 200 ? 1 : 2));
        assert(ops.received == payload.substr(0, sent));
    }

    // Nonblocking EINPROGRESS connect + EINTR + short writes + EAGAIN completes within deadline.
    {
        FakeUploadOps ops;
        ops.connect_rc = -1;
        ops.connect_err = EINPROGRESS;
        ops.connect_eintr = 2;
        ops.chunk_size = 3;
        ops.eagain_every = 2;
        ops.poll_step_ms = 50;
        const std::size_t sent = discord::upload_core_bytes(payload.data(), payload.size(), 10000, ops);
        assert(sent == payload.size() && ops.received == payload);
        assert(ops.now < 10000);
    }

    // Stalled EINPROGRESS connect is cancelled at the 10 s deadline.
    {
        FakeUploadOps ops;
        ops.connect_rc = -1;
        ops.connect_err = EINPROGRESS;
        ops.connect_stall_ms = 30000;
        const std::size_t sent = discord::upload_core_bytes(payload.data(), payload.size(), 10000, ops);
        assert(sent == 0 && ops.now == 10000);
    }

    // Async connect failure reported via SO_ERROR cancels immediately.
    {
        FakeUploadOps ops;
        ops.connect_rc = -1;
        ops.connect_err = EINPROGRESS;
        ops.sock_err = ECONNREFUSED;
        const std::size_t sent = discord::upload_core_bytes(payload.data(), payload.size(), 10000, ops);
        assert(sent == 0 && ops.send_calls == 0);
    }

    // Stalled send after partial write is cancelled at the 10 s deadline.
    {
        FakeUploadOps ops;
        ops.chunk_size = 4;
        ops.stall_after_send = 2; // sends 8 bytes, then stalls
        const std::size_t sent = discord::upload_core_bytes(payload.data(), payload.size(), 10000, ops);
        assert(sent == 8 && sent < payload.size() && ops.now == 10000);
    }

    // Remaining startup budget (< 10 s) caps the upload deadline inside the 15 s startup budget.
    {
        discord::CoreLauncher launcher;
        std::int64_t now = 12000; // 12 s into 15 s startup budget -> 3 s left
        std::int64_t seen_deadline = 0;
        const bool ok = launcher.launch(
            3000, [&] { return now; },
            [&](const char *, std::size_t, std::string &out) {
                out = payload;
                return true;
            },
            [&](const std::string &elf, std::int64_t deadline) {
                seen_deadline = deadline;
                FakeUploadOps ops;
                ops.now = now;
                ops.chunk_size = 4;
                ops.stall_after_send = 1;
                const std::size_t sent = discord::upload_core_bytes(elf.data(), elf.size(), deadline, ops);
                now = ops.now;
                return sent;
            });
        assert(!ok && seen_deadline == 15000 && now == 15000);
    }
}

void test_fallback_rotation_and_retention()
{
    discord::CoreLauncher launcher;
    std::int64_t now = 100000;
    std::map<std::string, std::string> files = {
        {"/app0/assets/dcord.elf", "bundled-v2"},
        {"/app0/assets/ps5-discord.elf", "legacy-bundled"},
        {"/app0/assets/dcord.prev.elf", "broken-prev"},
        {"/app0/assets/ps5-discord.prev.elf", "working-legacy-prev"},
    };
    auto read_fake = [&](const char *path, std::size_t max_bytes, std::string &out) {
        const auto it = files.find(path);
        if (it == files.end() || it->second.empty() || it->second.size() > max_bytes)
            return false;
        out = it->second;
        return true;
    };
    bool stall_upload = false;
    auto upload_fake = [&](const std::string &elf, std::int64_t) -> std::size_t {
        return stall_upload ? elf.size() / 2 : elf.size();
    };
    auto run_launch = [&](std::string &chosen, bool &is_fallback) {
        now += discord::kCoreStartCooldownMs;
        chosen.clear();
        is_fallback = false;
        return launcher.launch(discord::kCoreUploadTimeoutMs, [&] { return now; }, read_fake, upload_fake, &chosen,
                               &is_fallback);
    };

    std::string chosen;
    bool fb = false;

    // Sends 1..3 try the bundled core.
    for (int i = 0; i < 3; ++i)
    {
        assert(run_launch(chosen, fb));
        assert(chosen == "/app0/assets/dcord.elf" && !fb);
    }

    // Send 4 enters fallback mode: tries dcord.prev.elf first.
    assert(run_launch(chosen, fb));
    assert(chosen == "/app0/assets/dcord.prev.elf" && fb);
    // Suppose dcord.prev.elf answered with an incompatible API version -> not confirmed.
    assert(!launcher.observe_state(false, "0.5.0", "0.7.0"));
    assert(launcher.sends == 4);

    // An incompatible answering core counts toward fallback rotation.
    assert(run_launch(chosen, fb));
    assert(chosen == "/app0/assets/ps5-discord.prev.elf" && fb);

    // If ps5-discord.prev.elf also fails to answer, consecutive sends rotate through bundled
    // candidates and wrap around rather than starving any candidate.
    assert(run_launch(chosen, fb));
    assert(chosen == "/app0/assets/dcord.elf" && !fb);
    assert(run_launch(chosen, fb));
    assert(chosen == "/app0/assets/ps5-discord.elf" && !fb);
    assert(run_launch(chosen, fb));
    assert(chosen == "/app0/assets/dcord.prev.elf" && fb);

    // A stalled retry must retain the identity of the prior complete fallback upload.
    stall_upload = true;
    assert(!run_launch(chosen, fb));
    assert(chosen == "/app0/assets/ps5-discord.prev.elf" && fb);
    assert(launcher.pending_fallback_path == "/app0/assets/dcord.prev.elf");
    assert(launcher.observe_state(true, "0.6.0-alpha.2", "0.7.0"));
    assert(launcher.confirmed_fallback_path == "/app0/assets/dcord.prev.elf");
    assert(!launcher.observe_state(false, "0.6.0-alpha.2", "0.7.0"));
    stall_upload = false;

    // Advance cursor back to ps5-discord.prev.elf with an oversized/empty dcord.prev.elf skipped immediately.
    files["/app0/assets/dcord.prev.elf"].clear(); // unreadable/empty -> skipped in same call
    launcher.fallback_cursor = 0;
    assert(run_launch(chosen, fb));
    assert(chosen == "/app0/assets/ps5-discord.prev.elf" && fb);

    // Compatible state confirms ps5-discord.prev.elf for this launch.
    launcher.note_core_answered();
    assert(launcher.observe_state(true, "0.6.0-alpha.2", "0.7.0"));
    files["/app0/assets/dcord.prev.elf"] = "broken-prev";

    // Subsequent disconnect/relaunch MUST keep the confirmed compatible fallback, not rotate away.
    assert(run_launch(chosen, fb));
    assert(chosen == "/app0/assets/ps5-discord.prev.elf" && fb);
    assert(launcher.observe_state(true, "0.6.0-alpha.2", "0.7.0"));
    assert(run_launch(chosen, fb));
    assert(chosen == "/app0/assets/ps5-discord.prev.elf" && fb);
}
} // namespace

int main()
{
    test_startup_worker();
    test_elf_size_cap();
    test_upload_deadline();
    test_fallback_rotation_and_retention();
    std::puts("Client core launch: 64 MiB ELF cap, 10 s connect/send deadline, startup budget cap, fallback rotation and retention passed");
    return 0;
}
