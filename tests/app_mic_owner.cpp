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
namespace hui::sys {
void log(const char *format, ...) { if (std::strstr(format, "close failed after 3 attempts")) ++close_logs; }
std::int64_t monotonic_us() { return 10000000; }
void sleep_us(std::uint32_t)
{
    ++sleeps;
    assert(sleeps < 20);
    if (!opens || (read_fails && closes >= 3) || active->mic_closed_.load() == (std::uint64_t{3} << 32)) active->stop_.store(true);
}
}
int main()
{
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
