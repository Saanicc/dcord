// SPDX-License-Identifier: GPL-3.0-or-later
#include "../vendor/shellui-loader/loader_control.h"
#include "../vendor/shellui-loader/prologue.hpp"
#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <pthread.h>
#include <signal.h>
#include <sys/wait.h>
#include <thread>
#include <type_traits>
#include <unistd.h>
int overlay_abort_requested = 0;
static_assert(!std::is_volatile_v<decltype(overlay_abort_requested)>);
int main() {
    // Cross-thread cancellation; suitable for the existing HOST_SAN=thread lane.
    std::atomic<unsigned> reads{0};
    std::thread loader([&] { while (!overlay_cancelled()) reads.fetch_add(1); });
    while (reads.load() < 1000) std::this_thread::yield();
    overlay_cancel(); loader.join(); assert(overlay_cancelled());
    // Final cutoff must complete even with both stdio and a log mutex held.
    pid_t child = fork(); assert(child >= 0);
    if (!child) {
        alarm(2);
        flockfile(stderr);
        pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
        assert(!pthread_mutex_lock(&lock));
        std::thread watchdog([] { overlay_watchdog_cutoff(); });
        watchdog.join(); _Exit(99);
    }
    int status; pid_t ended;
    do { ended = waitpid(child, &status, 0); } while (ended < 0 && errno == EINTR);
    assert(ended == child && WIFEXITED(status) && WEXITSTATUS(status) == 1);
    for (uint8_t opcode : {uint8_t(0x81), uint8_t(0xc7)}) {
        const uint8_t wide[] = {0x66, 0x48, opcode, 0xc0, 1, 2, 3, 4};
        assert(home_bridge::decode_relocatable_instruction(wide, sizeof wide) == sizeof wide);
        assert(!home_bridge::decode_relocatable_instruction(wide, sizeof wide - 1));
        const uint8_t narrow[] = {0x66, opcode, 0xc0, 1, 2};
        assert(home_bridge::decode_relocatable_instruction(narrow, sizeof narrow) == sizeof narrow);
    }
    const uint8_t pushes[][7] = {
        {0x68, 1, 2, 3, 4},
        {0x66, 0x68, 1, 2},
        {0x48, 0x68, 1, 2, 3, 4},
        {0x66, 0x48, 0x68, 1, 2, 3, 4},
        {0x66, 0x40, 0x68, 1, 2},
    };
    const size_t lengths[] = {5, 4, 6, 7, 5};
    for (size_t i = 0; i < sizeof lengths / sizeof lengths[0]; ++i) {
        assert(home_bridge::decode_relocatable_instruction(pushes[i], sizeof pushes[i]) == lengths[i]);
        for (size_t n = 0; n < lengths[i]; ++n)
            assert(!home_bridge::decode_relocatable_instruction(pushes[i], n));
    }
}
