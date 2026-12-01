// SPDX-License-Identifier: AGPL-3.0-or-later
// Exercise the real mic loop with fake AudioIn and clock; never accesses hardware.
#include "../app/src/audio/stream_ring.hpp"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <pthread.h>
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
static int fake_open(int, int, int, unsigned, unsigned, unsigned)
{
    ++opens; return 17;
}
static int fake_input(int handle, void *buffer)
{
    assert(handle == 17);
    ++reads;
    std::memset(buffer, 0, hui::ps5::VoiceAudio::kGrainFrames * 2);
    if (read_fails) return -1;
    if (stop_during_input) {
        input_entered.store(true);
        while (!active->stop_.load()) std::this_thread::yield();
    } else active->mic_command_.store(std::uint64_t{3} << 32);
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
std::uintptr_t core_dlsym(const char *, const char *) { return 0; }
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
    const std::uint8_t wire[] = {'C', 0, 4, 0, 1, 0, 0, 0, 'L', 0, 2, 0, 0, 128};
    assert(voice_relay_feed(&parser, wire, 13, frame, &context));
    assert(meter.mic_level() == 0.0f); // Incomplete LE16 waits for its last byte.
    assert(voice_relay_feed(&parser, wire + 13, 1, frame, &context));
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

int main()
{
    selected_input_meter();
    hui::ps5::VoiceAudio mic;
    active = &mic;
    mic.want_mic_.store(true);
    mic.mic_run(); // User intent without core grant cannot open AudioIn.
    assert(!opens && !reads && !closes && mic.mic_finished_.load());
    mic.stop_.store(false); mic.mic_finished_.store(false); sleeps = 0;
    mic.mic_command_.store(2);
    close_fails = true;
    mic.mic_run();
    assert(opens == 1 && reads == 1 && closes == 2);
    assert(mic.mic_closed_.load() == (std::uint64_t{3} << 32) && mic.mic_finished_.load());
    // Persistent failures still acknowledge revoke after exactly three attempts.
    mic.stop_.store(false); mic.mic_finished_.store(false); mic.mic_closed_.store(256);
    mic.mic_command_.store(2); opens = reads = closes = sleeps = close_logs = 0;
    close_always_fails = true;
    mic.mic_run();
    assert(opens == 1 && reads == 1 && closes == 3 && close_logs == 1);
    assert(mic.mic_closed_.load() == (std::uint64_t{3} << 32) && mic.mic_finished_.load());
    // A read error must retire the bad handle, never retry input on it.
    mic.stop_.store(false); mic.mic_finished_.store(false); mic.mic_closed_.store(256);
    mic.mic_command_.store(2); opens = reads = closes = sleeps = close_logs = 0;
    read_fails = true; mic.mic_run();
    assert(opens == 1 && reads == 1 && closes == 3 && close_logs == 1 && mic.mic_finished_.load());
    // Exercise stop()'s real pthread_join with a permanently failing close.
    mic.stop_.store(false); mic.mic_finished_.store(false); mic.mic_closed_.store(256);
    mic.mic_command_.store(2); opens = reads = closes = sleeps = close_logs = 0;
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
