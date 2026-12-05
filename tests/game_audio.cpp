// SPDX-License-Identifier: AGPL-3.0-or-later
// The shared game-sound owner (src/bt/game_audio.cpp) against a fake Avcap2 library: the real
// bluev::AvcapCapture sits between them, so what the console would see (Initialize ... Terminate)
// is what is counted.
#define GA_TEST 1
#include "../src/bt/game_audio.cpp"

#include <atomic>
#include <cassert>
#include <cstdarg>
#include <cstdio>

// The production mute state machine runs unchanged, with only its external services faked.
struct TvFake
{
    std::atomic<int> marker{0}, inits{0}, calls{0}, muted{0}, unmuted{0};
    std::atomic<int> unmuteRc{0}, muteRc{0}, initFailures{0}, failedUnmutes{0}, notices{0};
    std::atomic<int> markerAttempts{0}, markerFailureLogs{0}, mutedLogs{0}, audioErrorLogs{0};
    std::atomic<bool> headset{false}, failMarker{false}, blockInit{false}, initBlocked{false};
    std::atomic<bool> holdInitCleanup{false}, initCleanupBlocked{false};
    std::atomic<int> admitted{0}, offWaiting{0}, deferred{0}, idleWait{0};
    std::atomic<bool> holdName{false}, nameBlocked{false};
} tv;
void gaTestTvIdleWait(bool retry) { tv.idleWait = retry ? 2 : 1; }
void gaTestTvCall() { ++tv.admitted; }
void gaTestTvOffWait() { ++tv.offWaiting; }
void gaTestTvDeferred() { ++tv.deferred; }
void gaTestTvInitFailed()
{
    tv.initCleanupBlocked = true;
    while (tv.holdInitCleanup) std::this_thread::yield();
}
void gaTestLog(const char* format, ...)
{
    char line[256];
    va_list args;
    va_start(args, format);
    std::vsnprintf(line, sizeof line, format, args);
    va_end(args);
    const std::string text(line);
    if (text.find("tv audio: not muting: marker write failed (") == 0) {
        assert(text == "tv audio: not muting: marker write failed (" + std::to_string(EACCES) + ")");
        ++tv.markerFailureLogs;
    }
    if (text == "tv audio: muted (headset has game audio)") ++tv.mutedLogs;
    if (text.find("tv audio: sceAudioOut init ") == 0) ++tv.audioErrorLogs;
}
extern "C" int data_tv_muted(const char*, int action)
{
    if (action < 0) return tv.marker;
    if (action == 1) {
        ++tv.markerAttempts;
        if (tv.failMarker) { errno = EACCES; return -1; }
    }
    tv.marker = action;
    return action;
}
extern "C" int sceAudioOutInit()
{
    ++tv.inits;
    if (tv.blockInit) {
        tv.initBlocked = true;
        while (tv.blockInit) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (tv.initFailures > 0) { --tv.initFailures; return -1; }
    return 0;
}
extern "C" int sceAudioOutSetAllMute(int value)
{
    assert(tv.marker == 1); // creation precedes mute; removal follows successful unmute
    ++tv.calls;
    if (value) { ++tv.muted; return tv.muteRc; }
    ++tv.unmuted;
    const int rc = tv.unmuteRc;
    if (rc != 0) ++tv.failedUnmutes;
    return rc;
}
extern "C" void notify_tv(int value, const char*) { tv.notices += value ? 1 : -1; }
bool tvHeadsetOut() { return tv.headset; }
bool tvPref() { return true; }
std::string tvHeadsetName()
{
    tv.nameBlocked = true;
    while (tv.holdName) std::this_thread::yield();
    return "test headset";
}

namespace bluev
{
void logLine(const char*, ...)
{
}
} // namespace bluev

using bluev::IAvcap2;

namespace
{
constexpr int kNothing = static_cast<int>(0x81950002u);

struct Fake final : IAvcap2
{
    std::atomic<int> inits{0}, terms{0}, opens{0}, closes{0}, starts{0}, stops{0};
    std::atomic<int> mode{0};        // 0 records, 1 read error, 2 nothing new, 3 oversized length
    std::atomic<int> failInits{0};   // Initialize fails this many times first
    std::atomic<int> initDelayMs{0}; // Initialize takes this long (a start in flight)
    std::atomic<unsigned> seq{0};
    std::atomic<int> silentReads{0};
    std::atomic<long long> lastRead{0};
    std::mutex progressMutex;
    std::condition_variable progress;
    void advance(std::atomic<int>& counter)
    {
        std::lock_guard<std::mutex> lock(progressMutex);
        ++counter;
        progress.notify_all();
    }
    template <class F> bool waitProgress(F ready)
    {
        std::unique_lock<std::mutex> lock(progressMutex);
        return progress.wait_for(lock, std::chrono::seconds(10), ready);
    }
    int initialize() override
    {
        advance(inits);
        if (initDelayMs > 0)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(initDelayMs.load()));
        }
        if (failInits > 0)
        {
            failInits--;
            return static_cast<int>(0x81950001u);
        }
        return 0;
    }
    int terminate() override
    {
        advance(terms);
        return 0;
    }
    int openAudio(void** handle) override
    {
        advance(opens);
        *handle = this;
        return 0;
    }
    int close(void*) override
    {
        advance(closes);
        return 0;
    }
    int start(void*) override
    {
        advance(starts);
        return 0;
    }
    int stop(void*) override
    {
        advance(stops);
        return 0;
    }
    int readAudio(void*, float* buffer, std::uint32_t maxBytes) override
    {
        std::this_thread::sleep_for(std::chrono::microseconds(500));
        if (mode == 1)
        {
            return static_cast<int>(0x81950009u);
        }
        if (mode == 2)
        {
            advance(silentReads);
            return kNothing;
        }
        if (mode == 3) return static_cast<int>(maxBytes) + 8;
        assert(maxBytes >= 480 * 8);
        unsigned s;
        {
            std::lock_guard<std::mutex> lock(progressMutex);
            s = seq++;
            progress.notify_all();
        }
        for (int i = 0; i < 480; i++)
        {
            buffer[2 * i] = static_cast<float>(s);
            buffer[2 * i + 1] = -static_cast<float>(s);
        }
        return 480 * 8;
    }
};

Options quick()
{
    Options o;
    o.backoffMs[0] = 20, o.backoffMs[1] = 40, o.backoffMs[2] = 80, o.backoffMs[3] = 160;
    o.stallMs = 300;
    o.firstMs = 100000; // off unless a test wants it
    o.verifyMs = 150;
    o.pollMs = 1;
    o.closeWaitMs = 2000;
    return o;
}

template <class F> bool until(F f, int ms = 3000)
{
    for (int i = 0; i < ms; i++)
    {
        if (f())
        {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return f();
}

// Reads what a consumer has until it has nothing: the first float of each record is its sequence.
std::vector<unsigned> drain(GameAudio& g, int id)
{
    std::vector<unsigned> seqs;
    static thread_local float buf[2048];
    for (int n; (n = g.read(id, buf, sizeof buf)) > 0;)
    {
        assert(n % 8 == 0);
        seqs.push_back(static_cast<unsigned>(buf[0]));
    }
    return seqs;
}

bool increasing(const std::vector<unsigned>& v)
{
    for (std::size_t i = 1; i < v.size(); i++)
    {
        if (v[i] != v[i - 1] + 1)
        {
            return false;
        }
    }
    return true;
}
} // namespace

namespace {
struct GameAudioTest
{
    static bool coherentRecovery(GameAudio& game, Fake& lib)
    {
        std::lock_guard<std::mutex> lock(game.m_mutex);
        if (game.m_state != GameAudio::State::Open || game.m_opens < 3) return false;
        assert(lib.terms >= 2 && lib.inits == lib.terms + 1);
        return true;
    }
    static void staleMuteNotice()
    {
        Fake lib;
        tv.idleWait = 0;
        GameAudio game(lib, [] { return true; }, quick());
        assert(until([] { return tv.idleWait != 0; }));
        std::unique_lock<std::mutex> lock(game.m_mutex);
        game.m_tvDirectory = "test-data";
        game.m_tvAppReady = true;
        game.m_slot[0].used = game.m_slot[0].headset = true;
        game.m_slot[0].active = Clock::now();
        tv.headset = true;
        tv.holdName = true; tv.nameBlocked = false;
        const int notices = tv.notices;
        lock.unlock();
        std::thread mute([&] {
            std::unique_lock<std::mutex> held(game.m_mutex);
            game.tvMute(held);
        });
        assert(until([] { return tv.nameBlocked.load(); }));
        game.tvOff(true);
        assert(tv.marker == 0 && tv.notices == notices);
        tv.holdName = false;
        mute.join();
        assert(tv.notices == notices && !game.m_tvNoticed);
        tv.headset = false;
    }
    static void recoveryAfterFailedInit()
    {
        for (bool failUnmute : {false, true})
        {
            Fake lib;
            tv.idleWait = 0;
            GameAudio game(lib, [] { return true; }, quick());
            assert(until([] { return tv.idleWait != 0; }));
            std::unique_lock<std::mutex> lock(game.m_mutex);
            game.m_tvDirectory = "test-data";
            game.m_tvAppReady = true;
            game.m_tvRecover = game.m_tvMayMuted = game.m_tvMuted = true;
            tv.marker = 1; tv.initFailures = 1;
            tv.unmuteRc = failUnmute ? -1 : 0;
            const int calls = tv.calls;
            game.tvMute(lock);
            assert(tv.calls == calls + 1 && tv.marker == (failUnmute ? 1 : 0));
            assert(game.m_tvMayMuted == failUnmute);
            if (failUnmute)
            {
                tv.unmuteRc = 0;
                game.m_tvInitRetryAt = Clock::time_point();
                game.tvMute(lock);
                assert(tv.marker == 0 && !game.m_tvMayMuted);
            }
        }
    }
    static void holderless_uncertain_mute()
    {
        Fake lib;
        tv.idleWait = 0;
        GameAudio game(lib, [] { return true; }, quick());
        assert(until([] { return tv.idleWait != 0; }));
        std::unique_lock<std::mutex> lock(game.m_mutex);
        game.m_tvDirectory = "test-data";
        game.m_tvAppReady = true;
        game.m_slot[0].used = game.m_slot[0].headset = true;
        game.m_slot[0].active = Clock::now();
        tv.headset = true;tv.muteRc = -1;
        game.tvMute(lock);
        assert(game.m_tvMayMuted && !game.m_tvMuted);
        game.m_tvInitRetryAt = Clock::time_point::max(); // Freeze retry until explicitly advanced.
        game.m_slot[0].used = false;
        assert(game.m_holders == 0);
        tv.headset = false;tv.idleWait = 0;
        // Wake the initial indefinite wait using its existing recovery predicate.
        game.m_tvRecover = true;
        game.m_wake.notify_all();
        lock.unlock();
        assert(until([] { return tv.idleWait != 0; }));
        lock.lock();
        assert(tv.idleWait == 2 && game.m_tvMayMuted && !game.m_tvRecover);
        // Advance retry explicitly and run the same restoration operation, still holderless.
        game.m_tvInitRetryAt = Clock::time_point();
        game.tvMute(lock);
        assert(!game.m_tvMayMuted && !game.m_tvMuted && tv.marker == 0);
        tv.muteRc = 0;
    }
    static void generation_and_verification()
    {
        Fake lib;GameAudio game(lib, [] { return true; }, quick());
        std::unique_lock<std::mutex> lock(game.m_mutex);
        auto& slot = game.m_slot[0];slot.used = true;
        float samples[4] = {1,1,1,1};
        game.m_generation = 1;game.fanOut(samples, 4);
        lock.unlock();float out[4];int gap = -1;
        assert(game.read(0, out, sizeof out, 0, &gap) == sizeof out && gap == 0);
        lock.lock();game.fanOut(samples, 4); // Old generation still queued.
        game.m_generation = 2;game.fanOut(samples, 4);
        lock.unlock();
        assert(game.read(0, out, 0, 0, &gap) == 0 && gap == 0); // Empty read cannot consume cut.
        assert(game.read(0, out, sizeof out, 0, &gap) == sizeof out && gap == 0);
        assert(game.read(0, out, sizeof out, 0, &gap) == sizeof out && gap == 1);
        lock.lock();
        game.m_verifyAt = Clock::now();game.m_verifySeen = game.m_records;
        game.failed(lock, "test generation failure");
        assert(game.m_verifyAt == Clock::time_point()); // R4-15: old timer cannot reach new opening.
        slot.used = false;
    }
};
}

int main()
{
    GameAudioTest::holderless_uncertain_mute();
    GameAudioTest::generation_and_verification();
    int cases = 0;
    // R4-2: failed normal unmute retries without a new wanted-state transition.
    {
        Fake lib;Options options = quick();options.tvInitRetryMs = 10;
        tv.marker = 1;tv.unmuteRc = -1;
        const int failed = tv.failedUnmutes.load();
        GameAudio game(lib, [] { return true; }, options);
        game.tvStart("test-data");game.tvAppReady();
        assert(until([&] { return tv.failedUnmutes > failed; }));
        tv.unmuteRc = 0;
        assert(until([] { return tv.marker == 0; }));
        game.tvOff(true);
        // Keep original fixture's absolute counters meaningful.
        tv.inits = tv.calls = tv.muted = tv.unmuted = tv.failedUnmutes = 0;
    }
    // No marker: startup and quit do not initialize or call sceAudioOut.
    {
        Fake lib;
        GameAudio g(lib, [] { return true; }, quick());
        g.tvStart("test-data");
        g.tvAppReady();
        g.tvOff(true);
        assert(tv.inits == 0 && tv.calls == 0 && tv.marker == 0);
        cases++;
    }
    // Marker recovery waits for app readiness, even with no capture consumer.
    {
        tv.marker = 1;
        Fake lib;
        GameAudio g(lib, [] { return true; }, quick());
        g.tvStart("test-data");
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        assert(tv.calls == 0);
        g.tvAppReady();
        assert(until([] { return tv.marker == 0; }));
        assert(tv.inits == 1 && tv.unmuted == 1 && tv.notices == 0);
        g.tvOff(true);
        assert(tv.calls == 1);
        cases++;
    }
    // No app: recovery falls back to the startup deadline; failed unmute retains marker.
    {
        tv.marker = 1;
        tv.unmuteRc = -1;
        const int before = tv.calls;
        Fake lib;
        Options o = quick();
        o.tvRecoveryMs = 80;
        GameAudio g(lib, [] { return true; }, o);
        g.tvStart("test-data");
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        assert(tv.calls == before);
        assert(until([] { return tv.failedUnmutes == 1; }));
        assert(tv.marker == 1);
        tv.unmuteRc = 0;
        g.tvOff(true); // quit retries a possibly muted TV, despite failed recovery
        assert(tv.marker == 0);
        cases++;
    }
    // Final unmute waits for startup too, and finishes before quit returns.
    {
        tv.marker = 1;
        const int calls = tv.calls;
        Fake lib;
        Options o = quick();
        o.tvRecoveryMs = 60000;
        GameAudio g(lib, [] { return true; }, o);
        g.tvStart("test-data");
        std::atomic<bool> done{false};
        const int waiting = tv.offWaiting;
        std::thread quit([&] { g.tvOff(true); done = true; });
        assert(until([&] { return tv.offWaiting == waiting + 1; }));
        assert(!done && tv.calls == calls);
        g.tvAppReady();
        quit.join();
        assert(done && tv.marker == 0 && tv.calls == calls + 1);
        cases++;
    }
    // Recovery and quit both queue while init holds the call lock. Recovery
    // attempts unmute even after failed init; quit must not issue a late mute.
    for (bool ready : {true, false})
    for (int failures : {0, 1, 2})
    {
        tv.marker = 1;
        tv.initFailures = failures;
        tv.blockInit = true;
        tv.initBlocked = false;
        const int calls = tv.calls, admitted = tv.admitted, muted = tv.muted, inits = tv.inits;
        Fake lib;
        Options o = quick();
        o.tvRecoveryMs = ready ? 60000 : 30;
        GameAudio g(lib, [] { return true; }, o);
        g.tvStart("test-data");
        if (ready) g.tvAppReady();
        assert(until([] { return tv.initBlocked.load(); }));
        std::thread quit([&] { g.tvOff(true); });
        assert(until([&] { return tv.admitted >= admitted + 2; }));
        tv.blockInit = false;
        quit.join();
        assert(tv.marker == 0 && tv.calls == calls + 1);
        assert(tv.muted == muted); // no late mute, including after failed recovery
        assert(tv.inits == inits + 1);
        assert(tv.initFailures == std::max(0, failures - 1));
        tv.initFailures = 0;
        g.tvOff(true);
        assert(tv.calls == calls + 1);
        cases++;
    }
    // Real mute writes marker first; successful unmute removes it and balances notifications.
    {
        tv.headset = true;
        Fake lib;
        Options o = quick();
        o.tvRecoveryMs = 60000;
        o.tvInitRetryMs = 100;
        const int calls = tv.calls, inits = tv.inits;
        tv.initFailures = 1;
        tv.holdInitCleanup = true;
        tv.initCleanupBlocked = false;
        GameAudio g(lib, [] { return true; }, o);
        g.tvStart("test-data");
        const int id = g.acquire(true);
        assert(until([&] { return g.live(); }));
        float buf[960];
        const int deferred = tv.deferred;
        g.read(id, buf, sizeof buf);
        assert(until([&] { return tv.deferred > deferred; }));
        assert(tv.calls == calls && tv.inits == inits);
        g.tvAppReady();
        assert(until([] { return tv.initCleanupBlocked.load(); }));
        assert(tv.inits == inits + 1 && tv.calls == calls);
        assert(tv.marker == 0); // failed init must not leave recovery evidence
        tv.holdInitCleanup = false; // retries cannot race the cleanup assertions above
        assert(until([&] {
            g.read(id, buf, sizeof buf);
            return tv.muted == 1 && tv.notices == 1;
        }));
        assert(tv.inits == inits + 2);
        assert(tv.marker == 1);
        tv.unmuteRc = -1;
        g.tvOff(true);
        assert(tv.marker == 1 && tv.notices == 1);
        tv.unmuteRc = 0;
        g.tvOff(true);
        assert(tv.marker == 0 && tv.notices == 0);
        g.release(id);
        tv.headset = false;
        cases++;
    }
    // Marker failures log once per attempt and back off while the wanted state stays true.
    {
        assert(Options().tvMarkerRetryMs == 30000);
        const int before = tv.calls, initBefore = tv.inits;
        const int attempts = tv.markerAttempts, logs = tv.markerFailureLogs;
        const int mutedLogs = tv.mutedLogs, errors = tv.audioErrorLogs;
        tv.headset = true;
        tv.failMarker = true;
        Fake lib;
        Options o = quick();
        o.tvMarkerRetryMs = 200;
        GameAudio g(lib, [] { return true; }, o);
        g.tvStart("test-data");
        g.tvAppReady();
        const int id = g.acquire(true);
        assert(until([&] { return g.live(); }));
        float buf[960];
        assert(until([&] {
            g.read(id, buf, sizeof buf);
            return tv.markerFailureLogs == logs + 1;
        }));
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        assert(tv.markerAttempts == attempts + 1 && tv.markerFailureLogs == logs + 1);
        assert(tv.calls == before && tv.inits == initBefore && tv.marker == 0);
        assert(tv.mutedLogs == mutedLogs && tv.audioErrorLogs == errors);
        // A short test interval stands in for the production 30 seconds.
        assert(until([&] {
            g.read(id, buf, sizeof buf);
            return tv.markerFailureLogs == logs + 2;
        }));
        assert(tv.markerAttempts == attempts + 2);
        assert(tv.mutedLogs == mutedLogs && tv.audioErrorLogs == errors);
        tv.headset = false;
        g.tvOff(true);
        g.release(id);
        tv.failMarker = false;
        cases++;
    }
    // Wanted false then true clears the failure backoff without waiting 30 seconds.
    {
        const int logs = tv.markerFailureLogs;
        tv.headset = true;
        tv.failMarker = true;
        Fake lib;
        GameAudio g(lib, [] { return true; }, quick());
        g.tvStart("test-data");
        g.tvAppReady();
        const int id = g.acquire(true);
        assert(until([&] { return g.live(); }));
        float buf[960];
        assert(until([&] {
            g.read(id, buf, sizeof buf);
            return tv.markerFailureLogs == logs + 1;
        }));
        tv.headset = false;
        g.tvOff(false); // synchronously observe wanted=false
        tv.failMarker = false;
        const int mutedLogs = tv.mutedLogs;
        tv.headset = true;
        assert(until([&] {
            g.read(id, buf, sizeof buf);
            return tv.mutedLogs == mutedLogs + 1;
        }));
        assert(tv.marker == 1);
        g.tvOff(true);
        g.release(id);
        tv.headset = false;
        cases++;
    }
    // A real SetAllMute failure must not produce a successful "muted" log either.
    {
        const int errors = tv.audioErrorLogs, mutedLogs = tv.mutedLogs;
        tv.headset = true;
        tv.muteRc = -1;
        Fake lib;
        GameAudio g(lib, [] { return true; }, quick());
        g.tvStart("test-data");
        g.tvAppReady();
        const int id = g.acquire(true);
        assert(until([&] { return g.live(); }));
        float buf[960];
        assert(until([&] {
            g.read(id, buf, sizeof buf);
            return tv.audioErrorLogs == errors + 1;
        }));
        assert(tv.mutedLogs == mutedLogs && tv.marker == 1);
        // The failed mute may have muted the TV anyway: losing the headset must unmute it.
        const int unmuted = tv.unmuted;
        tv.headset = false;
        assert(until([&] {
            g.read(id, buf, sizeof buf);
            return tv.unmuted > unmuted && tv.marker == 0;
        }));
        g.tvOff(true);
        g.release(id);
        tv.headset = false;
        tv.muteRc = 0;
        cases++;
    }
    // Queue snapshots count unread frames, preserve pending gaps, and are per consumer.
    {
        Fake lib;
        lib.mode = 2;
        GameAudio g(lib, [] { return true; }, quick());
        const int a = g.acquire(), b = g.acquire();
        int gap = 1;
        assert(g.queued(-1, &gap) == 0 && !gap);
        assert(g.queued(a, &gap) == 0 && !gap);
        assert(until([&] { return g.live(); }));
        lib.mode = 0;
        assert(until([&] { return g.queued(a) >= 2400; }));
        lib.mode = 2;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        const unsigned queued = g.queued(a);
        assert(queued == g.queued(b));
        float pcm[200];
        assert(g.read(a, pcm, sizeof pcm) == sizeof pcm);
        assert(g.queued(a) == queued - 100 && g.queued(b) == queued);
        g.release(a);
        assert(g.queued(a, &gap) == 0 && !gap);
        g.release(b);
        cases++;
    }

    // Headset and Go Live: one capture (one Initialize), both get the records in order; Go Live
    // letting go leaves the headset receiving; the last release terminates exactly once.
    {
        Fake lib;
        GameAudio g(lib, [] { return true; }, quick());
        assert(!g.live());
        const int headset = g.acquire(), golive = g.acquire();
        assert(headset >= 0 && golive >= 0 && headset != golive);
        assert(until([&] { return g.live(); }));
        assert(lib.inits == 1 && lib.opens == 1 && lib.starts == 1);
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        const auto a = drain(g, headset), b = drain(g, golive);
        assert(a.size() > 10 && b.size() > 10 && increasing(a) && increasing(b));
        g.release(golive);
        assert(lib.terms == 0 && lib.closes == 0 && g.live()); // the headset still holds it
        drain(g, headset);
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        const auto c = drain(g, headset);
        assert(c.size() > 5 && increasing(c));
        assert(g.read(golive, nullptr, 0) == -1); // a released id reads nothing
        g.release(headset);
        assert(lib.terms == 1 && lib.closes == 1 && lib.stops == 1 && !g.live());
        g.release(headset); // twice is harmless
        assert(lib.terms == 1);
        cases++;
    }

    // Three simultaneous consumers: BT, Go Live, USB headset. Releasing each
    // independently preserves the other queues and the one underlying capture.
    {
        Fake lib;
        lib.mode = 2; // Hold production until every consumer has subscribed.
        GameAudio g(lib, [] { return true; }, quick());
        const int bt = g.acquire(), golive = g.acquire(), usb = g.acquire();
        assert(bt >= 0 && golive >= 0 && usb >= 0 && bt != golive && bt != usb && usb != golive);
        assert(until([&] { return g.live(); }));
        lib.mode = 0;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        lib.mode = 2; // Freeze queues before comparing their shared records.
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        const auto a = drain(g, bt), b = drain(g, golive), c = drain(g, usb);
        assert(a.size() > 5 && b.size() > 5 && c.size() > 5);
        assert(increasing(a) && increasing(b) && increasing(c));
        assert(a.front() == b.front() && b.front() == c.front());
        assert(lib.inits == 1);
        lib.mode = 0;
        g.release(bt);
        assert(lib.terms == 0 && g.live());
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        assert(drain(g, usb).size() > 3 && drain(g, golive).size() > 3);
        g.release(golive);
        assert(lib.terms == 0 && g.live());
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        assert(drain(g, usb).size() > 3);
        g.release(usb);
        assert(lib.inits == 1 && lib.terms == 1 && !g.live());
        cases++;
    }

    // The other order: the headset leaves first, Go Live keeps the capture and is the last out.
    {
        Fake lib;
        GameAudio g(lib, [] { return true; }, quick());
        const int golive = g.acquire(), headset = g.acquire();
        assert(until([&] { return g.live(); }));
        g.release(headset);
        assert(lib.terms == 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        assert(drain(g, golive).size() > 5);
        g.release(golive);
        assert(lib.terms == 1 && lib.inits == 1);
        // A new holder opens it again, cleanly.
        const int again = g.acquire();
        assert(until([&] { return g.live(); }) && lib.inits == 2);
        g.release(again);
        assert(lib.terms == 2);
        cases++;
    }

    // Reads fail while held: the capture is closed (one Terminate) and opened again by itself after
    // the backoff; reads say -1 meanwhile and records flow again afterwards.
    {
        Fake lib;
        GameAudio g(lib, [] { return true; }, quick());
        const int id = g.acquire();
        assert(until([&] { return g.live(); }));
        lib.mode = 1;
        assert(until([&] { return lib.terms >= 1; }));
        float buf[2048];
        assert(until([&] { return g.read(id, buf, sizeof buf) == -1; }));
        lib.mode = 0;
        assert(until([&] { return g.live() && lib.opens >= 2; }));
        assert(lib.inits == lib.terms + 1); // every open but the last was terminated
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        assert(drain(g, id).size() > 3);
        g.release(id);
        assert(lib.inits == lib.terms);
        cases++;
    }

    // While it stays broken the reopen is paced by the backoff (not a spin), and a first open that
    // fails (the audio service is not ready yet) is retried too.
    {
        Fake lib;
        lib.failInits = 3;
        GameAudio g(lib, [] { return true; }, quick());
        const int id = g.acquire();
        assert(until([&] { return g.live(); }));
        assert(lib.inits == 4 && lib.opens == 1); // 20 + 40 + 80 ms of waiting, three failures
        lib.mode = 1;
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        assert(lib.inits <= 4 + 6); // at 20..160 ms apart, not thousands
        g.release(id);
        cases++;
    }

    // Nobody holds it: nothing is opened, and a broken source is left alone.
    {
        Fake lib;
        GameAudio g(lib, [] { return true; }, quick());
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        assert(lib.inits == 0);
        const int id = g.acquire();
        assert(until([&] { return g.live(); }));
        g.release(id);
        const int before = lib.inits;
        lib.mode = 1;
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        assert(lib.inits == before && lib.terms == 1 && !g.live());
        cases++;
    }

    // Bounded queues: a consumer that never reads loses its oldest records, the other one (and the
    // capture thread) are not held up by it.
    {
        Fake lib;
        GameAudio g(lib, [] { return true; }, quick());
        const int idle = g.acquire(), busy = g.acquire();
        assert(until([&] { return g.live(); }));
        std::vector<unsigned> seen;
        auto stop = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
        while (std::chrono::steady_clock::now() < stop)
        {
            auto s = drain(g, busy);
            seen.insert(seen.end(), s.begin(), s.end());
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        assert(seen.size() > 600 && increasing(seen)); // 480-frame records, nothing lost for the reader
        assert(g.dropped(idle) > 0 && g.dropped(busy) == 0);
        int gap = 0;
        assert(g.queued(idle, &gap) <= kQueueFrames && gap);
        g.queued(idle, &gap);
        assert(gap); // observing a discontinuity must not consume it
        const auto kept = drain(g, idle);
        assert(kept.size() * 480 <= kQueueFrames + 480 && increasing(kept));
        assert(kept.back() + 100 > seen.back()); // what is kept is the newest
        g.release(idle);
        g.release(busy);
        cases++;
    }

    // Records stop arriving after they had been flowing: reopened. And after a consumer leaves
    // while another stays, a silent source is looked at again (verify), reopened once.
    {
        Fake lib;
        GameAudio g(lib, [] { return true; }, quick());
        const int id = g.acquire();
        assert(until([&] { return g.live(); }));
        assert(lib.waitProgress([&] { return lib.seq >= 1; }));
        lib.mode = 2;
        assert(lib.waitProgress([&] { return lib.terms >= 1; })); // after stallMs 300
        lib.mode = 0;
        assert(until([&] { return g.live() && lib.opens >= 2; }));
        g.release(id);
        cases++;
    }
    {
        Fake lib;
        Options o = quick();
        o.stallMs = 100000; // only the verify can notice
        GameAudio g(lib, [] { return true; }, o);
        const int headset = g.acquire(), golive = g.acquire();
        assert(until([&] { return g.live(); }));
        assert(lib.waitProgress([&] { return lib.seq >= 1; }));
        lib.mode = 2; // Go Live's session reset the capture: silence from here
        assert(lib.waitProgress([&] { return lib.silentReads >= 1; }));
        g.release(golive);
        assert(lib.waitProgress([&] { return lib.terms >= 1; }));
        const unsigned before = lib.seq;
        lib.mode = 0;
        assert(lib.waitProgress([&] { return lib.seq >= before + 5; }));
        assert(g.live() && lib.opens == 2);
        assert(drain(g, headset).size() > 3);
        g.release(headset);
        cases++;
    }

    // Opened but silent from the start (Initialize, Open and Start succeed, no record ever comes):
    // reopened with the backoff, not left open for ever.
    {
        Fake lib;
        lib.mode = 2;
        Options o = quick();
        o.firstMs = 100;
        GameAudio g(lib, [] { return true; }, o);
        const int id = g.acquire();
        assert(until([&] { return GameAudioTest::coherentRecovery(g, lib); }, 10000));
        lib.mode = 0; // and when sound comes it stays
        assert(until([&] { return g.live() && lib.opens >= 3; }));
        const int opens = lib.opens;
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        assert(lib.opens == opens && drain(g, id).size() > 3);
        g.release(id);
        cases++;
    }

    // Starvation after a reopen: the source fails, comes back silent, and is reopened again.
    {
        Fake lib;
        Options o = quick();
        o.firstMs = 100;
        GameAudio g(lib, [] { return true; }, o);
        const int id = g.acquire();
        assert(until([&] { return g.live(); }));
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        lib.mode = 1;
        assert(until([&] { return lib.terms >= 1; }));
        lib.mode = 2; // reopens fine, delivers nothing
        assert(until([&] { return lib.opens >= 3; }, 3000));
        lib.mode = 0;
        assert(until([&] { return g.live(); }));
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        assert(drain(g, id).size() > 2);
        g.release(id);
        cases++;
    }

    // A consumer leaves while another stays, and the capture never delivered anything: the check
    // after the release covers that too.
    {
        Fake lib;
        lib.mode = 2;
        Options o = quick(); // firstMs and stallMs far away: only the post-release check can notice
        o.stallMs = 100000;
        GameAudio g(lib, [] { return true; }, o);
        const int headset = g.acquire(), golive = g.acquire();
        assert(until([&] { return g.live(); }));
        g.release(golive);
        assert(until([&] { return lib.terms >= 1 && lib.opens >= 2; }, 2000));
        g.release(headset);
        cases++;
    }

    // A cut in the sound is reported: a consumer that fell behind (records dropped) is told, one that
    // kept up is not; a stale backlog is discarded when read; a reopened capture is a cut.
    {
        Fake lib;
        Options o = quick();
        o.stallMs = 100000; // isolate stale-queue behavior from the independent reopen deadline
        GameAudio g(lib, [] { return true; }, o);
        const int slow = g.acquire(), fast = g.acquire();
        assert(until([&] { return g.live(); }));
        float buf[2048];
        int disc = -1;
        auto stop = std::chrono::steady_clock::now() + std::chrono::milliseconds(800);
        int fast_cuts = 0;
        while (std::chrono::steady_clock::now() < stop)
        {
            while (g.read(fast, buf, sizeof buf, 0, &disc) > 0)
            {
                fast_cuts += disc;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        assert(fast_cuts == 0 && g.dropped(slow) > 0);
        assert(g.read(slow, buf, sizeof buf, 0, &disc) > 0 && disc == 1); // told once
        assert(g.read(slow, buf, sizeof buf, 0, &disc) > 0 && disc == 0);
        // A stall: the sound stops, the consumer wakes 300 ms later. Everything older than 100 ms is
        // gone when it reads (no stale sound passed off as current) and the next sound is a cut.
        const unsigned queued_after = lib.seq;
        assert(until([&] { return lib.seq >= queued_after + 8; }));
        lib.mode = 2;
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        const unsigned before = g.stale(fast);
        assert(g.read(fast, buf, sizeof buf, 100, &disc) == 0);
        assert(g.stale(fast) > before + 3);
        lib.mode = 0;
        int n = 0;
        assert(until([&] { return (n = g.read(fast, buf, sizeof buf, 100, &disc)) > 0; }));
        assert(disc == 1);
        {
            std::vector<unsigned> rest{static_cast<unsigned>(buf[0])};
            auto more = drain(g, fast);
            rest.insert(rest.end(), more.begin(), more.end());
            assert(increasing(rest));
        }
        // The capture fails and opens again: the next sound is a cut.
        drain(g, fast);
        lib.mode = 1;
        assert(until([&] { return lib.terms >= 1; }));
        lib.mode = 0;
        assert(until([&] { return g.live() && lib.opens >= 2; }));
        int cut = 0;
        assert(until([&] {
            int d = 0;
            const int r = g.read(fast, buf, sizeof buf, 0, &d);
            cut |= d;
            return r > 0 && cut;
        }));
        assert(cut == 1);
        g.release(slow);
        g.release(fast);
        cases++;
    }

    // The last release while a start is still in flight waits for it and for the cleanup:
    // Terminate has happened when release returns.
    {
        Fake lib;
        lib.initDelayMs = 300;
        GameAudio g(lib, [] { return true; }, quick());
        const int id = g.acquire();
        assert(until([&] { return lib.inits == 1; })); // Initialize is running
        g.release(id);
        assert(lib.terms == 1 && lib.closes == 1 && !g.live());
        // A new holder right after (teardown and reacquire racing) gets a clean open.
        lib.initDelayMs = 0;
        const int again = g.acquire();
        assert(until([&] { return g.live(); }));
        assert(lib.inits == lib.terms + 1);
        g.release(again);
        assert(lib.inits == lib.terms);
        cases++;
    }

    // Reads of any size: whole 8-byte frames, a record in pieces, nothing lost or repeated.
    {
        Fake lib;
        GameAudio g(lib, [] { return true; }, quick());
        const int id = g.acquire();
        assert(until([&] { return g.live(); }));
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        float buf[2048];
        assert(g.read(id, buf, 7) == 0); // less than a frame: nothing
        int got = g.read(id, buf, 100); // 12 frames
        assert(got == 96);
        const float first = buf[0];
        got = g.read(id, buf, 480 * 8); // the rest of that record: 468 frames
        assert(got == 468 * 8 && buf[0] == first);
        g.release(id);
        cases++;
    }

    // A library that cannot load yet: tried again, not given up on.
    {
        Fake lib;
        std::atomic<int> tries{0};
        GameAudio g(lib, [&] { return ++tries >= 3; }, quick());
        const int id = g.acquire();
        assert(until([&] { return g.live(); }));
        assert(tries == 3);
        g.release(id);
        cases++;
    }
    {
        Fake lib;
        bluev::AvcapCapture capture(lib);
        assert(capture.start());
        lib.mode = 3;
        float buffer[2] = {1, 2};
        assert(capture.read(buffer, sizeof buffer) == -1);
        assert(buffer[0] == 1 && buffer[1] == 2);
        capture.close();
    }
    GameAudioTest::staleMuteNotice();
    GameAudioTest::recoveryAfterFailedInit();
    std::printf("PASS: game audio owner: %d cases (acquire/release order, one Terminate, reopen, bounded queues, verify)\n", cases);
    return 0;
}
