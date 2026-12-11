// SPDX-License-Identifier: AGPL-3.0-or-later
// Exercise the real mic loop with fake AudioIn and clock; never accesses hardware.
#include "../app/src/audio/stream_ring.hpp"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <pthread.h>
#include <mutex>
#define private public
#include "../app/src/platform/ps5/voice_audio.hpp"
#undef private
#include "../app/src/platform/ps5/voice_audio.cpp"
#include <cassert>
#include <chrono>
#include <thread>

static hui::ps5::VoiceAudio *active;
static unsigned opens, reads, closes, sleeps;
static bool close_fails, close_always_fails, read_fails, stop_during_input;
static std::atomic<bool> input_entered{false};
static unsigned close_logs;
static int foreground_user = 7, last_open_user;
static bool switch_user_during_read;
static unsigned foreground_resolutions, reads_before_revoke = 1;
static int fake_foreground(int *user) { *user = foreground_user; return 0; }
static void set_control(hui::ps5::VoiceAudio &mic, std::int32_t user,
                        std::uint32_t identity = 1, std::uint8_t flags = 2)
{
    std::uint8_t control[12]{};
    mic_owner_pack(control + 4, static_cast<std::uint32_t>(user));
    mic_owner_pack(control + 8, identity);
    std::size_t played = 0;
    assert(mic.link_frame('C', flags, control, sizeof control, played));
}
static int fake_open(int user, int, int, unsigned, unsigned, unsigned)
{
    last_open_user = user;
    ++opens; return 17;
}
static int fake_input(int handle, void *buffer)
{
    assert(handle == 17);
    ++reads;
    std::fill_n(static_cast<std::int16_t *>(buffer), hui::ps5::VoiceAudio::kGrainFrames, last_open_user);
    if (read_fails) return -1;
    if (switch_user_during_read) { set_control(*active, 9, 2);switch_user_during_read = false;return 0; }
    if (stop_during_input) {
        input_entered.store(true);
        while (!active->stop_.load()) std::this_thread::yield();
    } else if (reads >= reads_before_revoke) active->mic_command_.store(std::uint64_t{3} << 32);
    return 0;
}
static int fake_close(int handle)
{
    assert(handle == 17);
    assert(active->mic_closed_.load() != (std::uint64_t{3} << 32)); // No premature close ACK.
    ++closes;
    if (close_always_fails) return -1;
    if (close_fails) { close_fails = false; return -1; }
    return 0;
}
extern "C" int sceKernelLoadStartModule(const char *, std::size_t, const void *, std::uint32_t, void *, int *)
{
    return 1;
}
extern "C" const char *sceKernelGetFsSandboxRandomWord() { return "test"; }
extern "C" int sceKernelDlsym(int, const char *name, void **address)
{
    if (!std::strcmp(name, "sceAudioInOpen")) *address = reinterpret_cast<void *>(fake_open);
    else if (!std::strcmp(name, "sceAudioInInput")) *address = reinterpret_cast<void *>(fake_input);
    else if (!std::strcmp(name, "sceAudioInClose")) *address = reinterpret_cast<void *>(fake_close);
    else return -1;
    return 0;
}
namespace hui::ps5 {
std::uintptr_t core_dlsym(const char *, const char *symbol) {
    if (std::strcmp(symbol, "sceUserServiceGetForegroundUser")) return 0;
    ++foreground_resolutions;
    return reinterpret_cast<std::uintptr_t>(fake_foreground);
}
}
static std::int64_t fake_now_us = 10000000;
namespace hui::sys {
void log(const char *format, ...) { if (std::strstr(format, "close failed after 3 attempts")) ++close_logs; }
std::int64_t monotonic_us() { return fake_now_us; }
void sleep_us(std::uint32_t)
{
    ++sleeps;
    assert(sleeps < 20);
    if (!opens || (read_fails && closes >= 3) || active->mic_closed_.load() == (std::uint64_t{3} << 32)) active->stop_.store(true);
}
}
// Feed the real framed callback in fragments, with no AudioIn grant.
static void selected_input_meter()
{
    hui::ps5::VoiceAudio meter;
    meter.set_wanted(true, true, true);
    meter.level_.store(0.9f); // A stale local reading cannot leak without a grant.
    voice_relay_parser parser{};
    std::size_t played = 0;
    struct Context { hui::ps5::VoiceAudio *meter; std::size_t *played; } context{&meter, &played};
    const auto frame = +[](void *opaque, std::uint8_t type, std::uint8_t flags,
                           const std::uint8_t *data, unsigned n) -> int {
        auto &ctx = *static_cast<Context *>(opaque);
        return ctx.meter->link_frame(type, flags, data, n, *ctx.played);
    };
    const std::uint8_t wire[] = {'C', 0, 12, 0, 1, 0, 0, 0, 7, 0, 0, 0, 1, 0, 0, 0, 'L', 0, 2, 0, 0, 128};
    assert(voice_relay_feed(&parser, wire, 21, frame, &context));
    assert(meter.mic_level() == 0.0f); // Incomplete LE16 waits for its last byte.
    assert(voice_relay_feed(&parser, wire + 21, 1, frame, &context));
    const float half = 32768.0f / 65535.0f;
    assert(std::fabs(meter.mic_level() - half) < 0.00001f);
    meter.level_.store(0.0f); // The suspended mic loop must not erase core telemetry.
    assert(std::fabs(meter.mic_level() - half) < 0.00001f);
    fake_now_us += 499999;
    assert(meter.mic_level() > 0.5f);
    ++fake_now_us;
    assert(meter.mic_level() == 0.0f); // Exactly 500 ms expires.
    const std::uint8_t full[] = {255, 255}, zero[] = {0, 0};
    assert(!meter.link_frame('L', 0, full, 1, played));
    assert(meter.link_frame('L', 0, full, 2, played) && meter.mic_level() == 1.0f);
    assert(meter.link_frame('L', 0, zero, 2, played) && meter.mic_level() == 0.0f);
    meter.mic_command_.store(2);
    meter.level_.store(0.7f);
    assert(meter.mic_level() == 0.7f); // App-owned AudioIn retains its local meter.
    assert(meter.link_frame('L', 0, full, 2, played) && meter.mic_level() == 1.0f);
    meter.set_wanted(true, false, true);
    assert(meter.mic_level() == 0.0f);
    assert(meter.link_frame('L', 0, full, 2, played)); // Queued telemetry during mute is ignored.
    meter.set_wanted(true, true, true);
    meter.mic_command_.store(0);
    assert(meter.mic_level() == 0.0f); // Unmute does not revive an old level.
    assert(meter.link_frame('L', 0, full, 2, played));
    meter.set_wanted(false, true, false);
    assert(meter.mic_level() == 0.0f);
    meter.set_wanted(true, true, true);
    assert(meter.mic_level() == 0.0f);
    assert(meter.link_frame('L', 0, full, 2, played));
    // Exercise the real link teardown without connecting or starting threads.
    meter.stop_.store(true); meter.mic_finished_.store(true);
    meter.link_run();
    meter.stop_.store(false);
    assert(meter.mic_level() == 0.0f && meter.core_level_at_.load() == 0);
    fake_now_us = 10000000;
}

// R12-2: connect_core_with_key uses bounded non-blocking connect and hello send,
// respects stop, and delivers the full "@" + version + key hello on loopback.
static void bounded_core_link()
{
    const std::string key(64, 'a');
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
    const std::uint16_t port = ntohs(addr.sin_port);

    // 1. Valid loopback server receives versioned hello and returns a non-blocking fd.
    std::string received;
    std::thread server([&] {
        int c = accept(srv, nullptr, nullptr);
        assert(c >= 0);
        char buf[128];
        while (received.size() < 66) {
            ssize_t r = recv(c, buf, sizeof buf, 0);
            if (r <= 0) break;
            received.append(buf, static_cast<std::size_t>(r));
        }
        assert(send(c, "OK", 2, 0) == 2);
        close(c);
    });
    std::atomic<bool> stop{false};
    int fd = hui::ps5::connect_core_with_key(port, key, &stop, 1000);
    assert(fd >= 0);
    assert((fcntl(fd, F_GETFL, 0) & O_NONBLOCK) != 0);
    close(fd);
    server.join();
    assert(received == std::string("@") + char(VOICE_RELAY_VERSION) + key);

    // 2. Pre-set stop cancels immediately; empty key fails immediately.
    stop.store(true);
    assert(hui::ps5::connect_core_with_key(port, key, &stop, 1000) == -1);
    stop.store(false);
    assert(hui::ps5::connect_core_with_key(port, "", &stop, 1000) == -1);

    // Admission EOF is retryable: a same-version core may still own the old socket.
    // Keep sending v3; never fall back to controls without user identity.
    std::thread old_core([&] {
        const int c = accept(srv, nullptr, nullptr);
        assert(c >= 0);
        char hello[66];
        assert(recv(c, hello, sizeof hello, MSG_WAITALL) == sizeof hello);
        assert(hello[1] == VOICE_RELAY_VERSION && hello[1] != 2);
        close(c);
    });
    bool refused = false;
    assert(hui::ps5::connect_core_with_key(port, key, &stop, 1000, &refused) == -1);
    old_core.join();
    assert(!refused);

    close(srv);
    // 3. Refused port returns -1 cleanly.
    assert(hui::ps5::connect_core_with_key(port, key, &stop, 500) == -1);
}

int main()
{
    bounded_core_link();
    selected_input_meter();
    // R6-4: framed playback-off discards old PCM, preserves PCM after boundary.
    {
        hui::ps5::VoiceAudio audio;
        float before[4] = {1,1,1,1}, after[2] = {2,2}, out[4] = {};
        assert(audio.playback_.write(before, 2) == 2);
        std::size_t played = 0; const std::uint8_t generation[12] = {};
        assert(audio.link_frame('C', 0, generation, 12, played));
        assert(audio.playback_.write(after, 1) == 1);
        assert(audio.playback_.read(out, 2) == 1 && out[0] == 2);
    }

    hui::ps5::VoiceAudio mic;
    active = &mic;
    mic.want_mic_.store(true);
    mic.mic_run(); // User intent without core grant cannot open AudioIn.
    assert(!opens && !reads && !closes && !foreground_resolutions && mic.mic_finished_.load());
    mic.stop_.store(false); mic.mic_finished_.store(false); sleeps = 0;
    set_control(mic, 7);
    close_fails = true;
    mic.mic_run();
    assert(opens == 1 && reads == 1 && closes == 2 && last_open_user == 7);
    assert(mic.mic_closed_.load() == (std::uint64_t{3} << 32) && mic.mic_finished_.load());
    // Core effective identity selects capture even while raw foreground is dummy.
    foreground_user = 9;
    mic.stop_.store(false); mic.mic_finished_.store(false); mic.mic_closed_.store(256);
    set_control(mic, 7); opens = reads = closes = sleeps = 0;
    mic.mic_run();
    assert(last_open_user == 7 && opens == 1 && !foreground_resolutions);
    // Account switch during a blocking input closes old handle before reopening new user.
    mic.mic_ring_.clear();
    foreground_user = 7;switch_user_during_read = true;reads_before_revoke = 3;
    mic.stop_.store(false);mic.mic_finished_.store(false);mic.mic_closed_.store(256);
    set_control(mic, 7);opens = reads = closes = sleeps = 0;
    mic.mic_run();
    assert(opens == 2 && reads == 3 && closes == 2 && last_open_user == 9);
    std::int16_t switched[hui::ps5::VoiceAudio::kGrainFrames * 2];
    assert(mic.mic_ring_.pop(switched, std::size(switched)) == hui::ps5::VoiceAudio::kGrainFrames);
    for (auto i = 0; i < hui::ps5::VoiceAudio::kGrainFrames; ++i) assert(switched[i] == 9);
    // Unknown identity never falls back to startup/raw user; legacy C fails closed.
    mic.stop_.store(false);mic.mic_finished_.store(false);mic.mic_closed_.store(256);
    set_control(mic, -1);opens = reads = closes = sleeps = 0;
    mic.mic_run();
    assert(!opens && !reads && !closes && !foreground_resolutions);
    std::size_t played = 0;const std::uint8_t legacy[4] = {};
    assert(!mic.link_frame('C', 2, legacy, sizeof legacy, played));
    reads_before_revoke = 1;
    // Persistent failures still acknowledge revoke after exactly three attempts.
    mic.stop_.store(false); mic.mic_finished_.store(false); mic.mic_closed_.store(256);
    set_control(mic, 7); opens = reads = closes = sleeps = close_logs = 0;
    close_always_fails = true;
    mic.mic_run();
    assert(opens == 1 && reads == 1 && closes == 3 && close_logs == 1);
    assert(mic.mic_closed_.load() == (std::uint64_t{3} << 32) && mic.mic_finished_.load());
    // A read error must retire the bad handle, never retry input on it.
    mic.stop_.store(false); mic.mic_finished_.store(false); mic.mic_closed_.store(256);
    set_control(mic, 7); opens = reads = closes = sleeps = close_logs = 0;
    read_fails = true; mic.mic_run();
    assert(opens == 1 && reads == 1 && closes == 3 && close_logs == 1 && mic.mic_finished_.load());
    // Exercise stop()'s real pthread_join with a permanently failing close.
    mic.stop_.store(false); mic.mic_finished_.store(false); mic.mic_closed_.store(256);
    set_control(mic, 7); opens = reads = closes = sleeps = close_logs = 0;
    read_fails = false; stop_during_input = true;
    assert(pthread_create(&mic.mic_thread_, nullptr, hui::ps5::VoiceAudio::mic_main, &mic) == 0);
    assert(pthread_create(&mic.link_thread_, nullptr, +[](void *) -> void * { return nullptr; }, nullptr) == 0);
    mic.started_ = true;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!input_entered.load()) { assert(std::chrono::steady_clock::now() < deadline); std::this_thread::yield(); }
    alarm(2); mic.stop(); alarm(0);
    assert(closes == 3 && close_logs == 1 && mic.mic_finished_.load() && !mic.started_);
    std::puts("app mic: grant gate, bounded close/ACK, read failure retirement and stop/join passed");
}
