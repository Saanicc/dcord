// SPDX-License-Identifier: AGPL-3.0-or-later
// Real pad code, with host Sony-service stubs: no controller/device needed.
#include "../app/src/platform/ps5/pad.cpp"
#include <cassert>

static int initial_user = 17, opened_user = -1;
static int open_calls, closes, terminations, initial_calls;
static bool fail_open, fail_initial;
static int foreground_user = -1; // -1: the query fails, as before the foreground rule
static std::int64_t clock_us = 10000000;
namespace hui::sys
{
void log(const char *, ...) {}
std::int64_t monotonic_us() { return clock_us; }
void sleep_us(std::uint32_t) { assert(false && "pad retries must never sleep"); }
}
extern "C"
{
int sceUserServiceInitialize(const void *) { return 0; }
int sceUserServiceTerminate() { ++terminations; return 0; }
int sceUserServiceGetInitialUser(int *user)
{
    ++initial_calls;
    *user = initial_user;
    return fail_initial ? -1 : 0;
}
int sceUserServiceGetForegroundUser(int *user)
{
    *user = foreground_user;
    return foreground_user < 0 ? -1 : 0;
}
int scePadInit() { return 0; }
int scePadOpen(int user, int, int, const void *)
{
    ++open_calls;
    opened_user = user;
    clock_us += 100; // Retry deadline must start after this attempt completes.
    return fail_open ? -1 : 7;
}
int scePadRead(int, RawPadSample *, int) { return 0; }
int scePadClose(int) { ++closes; return 0; }
int scePadSetVibrationMode(int, int) { return 0; }
int scePadSetVibration(int, const PadVibration *) { return 0; }
int scePadSetLightBar(int, const PadColor *) { return 0; }
}

int main()
{
    hui::ps5::Pad pad;
    // Missing core owner still opens initial user's pad immediately.
    pad.update_user(-1, clock_us);
    assert(pad.is_open() && pad.user() == 17 && initial_calls == 1 && open_calls == 1);
    pad.update_user(-1, clock_us);
    assert(open_calls == 1);
    // A newly known owner retargets immediately, then remains stable.
    pad.update_user(23, clock_us);
    assert(pad.user() == 23 && opened_user == 23 && closes == 1);
    pad.update_user(23, clock_us);
    pad.update_user(-1, clock_us); // transient/missing publication retains binding
    assert(open_calls == 2 && pad.user() == 23);
    // Failure closes the previous controller and releases user service.
    fail_open = true;
    pad.update_user(29, clock_us);
    assert(!pad.is_open() && pad.user() == -1 && open_calls == 3 && closes == 2);
    assert(terminations == 3);
    const auto completed = clock_us;
    pad.update_user(29, completed + 999999);
    assert(open_calls == 3);
    clock_us = completed + 1000000;
    pad.update_user(29, clock_us);
    assert(open_calls == 4 && !pad.is_open());
    // A different known owner bypasses a failed owner's cooldown.
    fail_open = false;
    pad.update_user(31, clock_us);
    assert(pad.user() == 31 && open_calls == 5);
    pad.close();
    fail_initial = true;
    assert(!pad.open());
    assert(!pad.is_open() && pad.user() == -1 && terminations == 6);
    // Failed startup fallback must not delay the first core-published owner.
    fail_initial = false;
    fail_open = true;
    pad.update_user(-1, clock_us);
    assert(!pad.is_open());
    const int attempts = open_calls;
    fail_open = false;
    pad.update_user(41, clock_us);
    assert(pad.user() == 41 && open_calls == attempts + 1);
    // The user on screen wins over the core's owner (the Go Live dummy keeps the real owner).
    foreground_user = 50;
    clock_us += 1000000; // the foreground is sampled once a second
    pad.update_user(41, clock_us);
    assert(pad.user() == 50 && opened_user == 50);
    // A failed foreground query falls back to the core's owner.
    foreground_user = -1;
    clock_us += 1000000;
    pad.update_user(41, clock_us);
    assert(pad.user() == 41);
}
