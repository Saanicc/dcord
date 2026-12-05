// SPDX-License-Identifier: AGPL-3.0-or-later
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <deque>
#include <functional>
#include <optional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#define BT_RADIO_TEST 1
#define private public
#include "../src/bt/headset.cpp"
#undef private
#include <unistd.h>

namespace {
static bool shutdownOnAccept;
void btTestRequestAccepted() { if (shutdownOnAccept) g_shutdown = true; }
}
static int playbackReads, selected = 1, coreLogLines;
extern "C" {
void log_printf(const char*, ...) { ++coreLogLines; }
int ga_live() { return 0; }
int ga_read(int, float*, unsigned) { return -1; }
int ga_acquire_headset() { return -1; }
void ga_release(int) {}
int prefs_get(const char* name) { return strcmp(name, "headset_volume") == 0 ? 100 : 1; }
int vau_ext_selected_out(vau_ext_owner) { return selected; }
size_t vau_ext_playback(vau_ext_owner, int16_t* stereo, size_t frames)
{
    ++playbackReads; std::fill_n(stereo, frames * 2, 1200); return frames;
}
}
// UBSan vptr metadata references these concrete platform types even though
// the Radio hardware lifecycle is not exercised. Define each key virtual
// function here so RTTI is emitted without linking platform implementations.
// Complete virtual tables use fail-fast stubs: an accidental hardware path
// must fail the test rather than silently succeed or access a device.
namespace bluev {
UsbHciTransport::~UsbHciTransport() = default;
void UsbHciTransport::select(const char*, const HciLayout&) { std::abort(); }
bool UsbHciTransport::open() { std::abort(); }
void UsbHciTransport::close() { std::abort(); }
bool UsbHciTransport::command(std::uint16_t, const std::uint8_t*, std::uint8_t) { std::abort(); }
bool UsbHciTransport::pump(std::uint32_t) { std::abort(); }
int UsbHciTransport::nextEvent(std::uint8_t*, int) { std::abort(); }
int UsbHciTransport::nextAcl(std::uint8_t*, int) { std::abort(); }
bool UsbHciTransport::sendAcl(const std::uint8_t*, std::uint32_t, std::uint32_t) { std::abort(); }
int UsbHciTransport::detectRoles(std::uint32_t) { std::abort(); }
std::string UsbHciTransport::describe(const char*) { std::abort(); }

UgenDevice::~UgenDevice() = default;
bool UgenDevice::open(const char*, int, int) { std::abort(); }
void UgenDevice::close() { std::abort(); }
bool UgenDevice::openTransfer(int, std::uint8_t, std::uint32_t) { std::abort(); }
std::uint8_t* UgenDevice::buffer(int) { std::abort(); }
bool UgenDevice::start(int, std::uint32_t) { std::abort(); }
bool UgenDevice::stop(int) { std::abort(); }
int UgenDevice::complete() { std::abort(); }
UsbTransferResult UgenDevice::result(int) { std::abort(); }
bool UgenDevice::control(std::uint8_t, const std::uint8_t*, std::uint16_t) { std::abort(); }
void UgenDevice::wait(std::uint32_t) { std::abort(); }

std::vector<UsbDevice> Ps5UsbDirectory::adapters() { std::abort(); }
bool Ps5UsbDirectory::nodeInfo(const char*, UsbDevice&) { std::abort(); }
bool Ps5UsbDirectory::discoverLayout(const char*, HciLayout&) { std::abort(); }
bool FileBondStore::hasKey(const BdAddr&, const BdAddr&) { std::abort(); }
bool FileBondStore::loadKey(const BdAddr&, const BdAddr&, BondKey&) { std::abort(); }
bool FileBondStore::saveKey(const BdAddr&, const BondKey&) { std::abort(); }
void FileBondStore::removeKey(const BdAddr&, const BdAddr&) { std::abort(); }
std::string FileBondStore::loadName(const BdAddr&) { std::abort(); }
void FileBondStore::saveName(const BdAddr&, const std::string&) { std::abort(); }
std::vector<BondEntry> FileBondStore::list(const BdAddr&) { std::abort(); }
void FileBondStore::forget(const BdAddr&) { std::abort(); }
bool FileFirmwareStore::read(const std::string&, std::vector<std::uint8_t>&) { std::abort(); }
std::uint64_t SystemClock::nowMs() { std::abort(); }
}

static void corePorts()
{
    CoreLog log;
    log.line("host line"); log.notify("host notification");
    assert(coreLogLines == 2);
    SharedGame game;
    game.acquire();
    assert(!game.live());
    game.m_id = 0; // exercise ga_read even when capture is down
    float pcm[2]{};
    assert(game.read(pcm, sizeof pcm) == -1 && !game.restart());
    game.release();
}

struct EmptyGame : bluev::IAudioSource {
    int result = -1;
    int read(float* pcm, std::uint32_t) override
    {
        if (result > 0) std::fill_n(pcm, result / sizeof(float), 0.25f);
        return result;
    }
    bool restart() override { return false; }
    long overruns() override { return 0; }
};
static void independentCallClock()
{
    BtAudioClock clock;
    assert(clock.frames(1000000, -1, 480) == 0);
    assert(clock.frames(1010000, -1, 480) == 480);
    assert(clock.frames(1010000, -1, 480) == 0);
    assert(clock.frames(1010000, 480, 480) == 480);
    assert(clock.frames(1015000, -1, 480) == 0);
    assert(clock.frames(1025000, -1, 480) == 240);
    // Multiple records drained together must all advance the deadline.
    assert(clock.frames(1025000, 480, 480) == 480);
    assert(clock.frames(1025000, 480, 480) == 480);
    assert(clock.frames(1040000, -1, 480) == 0);
    assert(clock.frames(1050000, 0, 480) == 0);
    assert(clock.frames(1050000, -1, 480) == 0);
    EmptyGame game; MixSource source(game); source.call = true;
    float pcm[960]{};
    source.m_audioClock.m_next = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count() - 10000;
    playbackReads = 0;
    assert(source.read(pcm, sizeof pcm) == sizeof pcm && playbackReads == 1);
    assert(pcm[959] > 0); // Closed capture still plays call voice.
    assert(source.restart());
    game.result = sizeof pcm;
    assert(source.read(pcm, sizeof pcm) == sizeof pcm && playbackReads == 2);
    game.result = 0;
    source.m_audioClock.m_next = 1; // Empty live capture, even well past deadline.
    assert(source.read(pcm, sizeof pcm) == 0 && playbackReads == 2);
    source.call = false; game.result = -1;
    assert(source.read(pcm, sizeof pcm) == -1 && playbackReads == 2);
    selected = 0; playbackReads = 0;
    assert(source.read(pcm, sizeof pcm) == -1 && playbackReads == 0);
    selected = 1;
}

static void burstyCaptureClock()
{
    BtAudioClock clock;
    int queued = 0, inserted = 0, trimmed = 0;
    long captured = 0;
    // 163 seconds of 40 ms capture bursts, drained as two records, with
    // empty live reads every 2 ms. Consume at 48 kHz; mirror A2DP's 100 ms
    // trim threshold to detect added audio accumulating in the queue.
    for (int ms = 0; ms < 163000; ms += 2)
    {
        const std::int64_t now = 1000000 + ms * 1000LL;
        if (ms % 40 == 0)
        {
            for (int frames : {1024, 896})
            {
                const int n = clock.frames(now, frames, 1024);
                assert(n == frames);
                captured += n;
                queued += n;
            }
        }
        const int silence = clock.frames(now, 0, 1024);
        inserted += silence;
        queued += silence;
        if (queued > 4800) { trimmed += queued - 2400; queued = 2400; }
        queued = std::max(0, queued - 96);
    }
    assert(captured == 163L * 48000 && inserted == 0 && trimmed == 0 && queued == 0);

    BtAudioClock closed;
    long callFrames = 0;
    for (int ms = 0; ms <= 163000; ms += 2)
        callFrames += closed.frames(1000000 + ms * 1000LL, -1, 1024);
    assert(callFrames == 163L * 48000); // No capture: call PCM stays clocked.
    assert(closed.frames(164000000, 480, 1024) == 480);
    assert(closed.frames(164002000, 0, 1024) == 0); // Resume stops fallback.
}
static void orderedBoundedRequests()
{
    char directory[] = "/tmp/w3-bt-radio-XXXXXX"; assert(mkdtemp(directory));
    g_onFile = std::string(directory) + "/on";
    g_started = true; g_shutdown = false; g_queue.clear();
    for (int i = 0; i < 1000; ++i) assert(hs_scan() == 0);
    assert(g_queue.size() == 1);
    for (int i = 0; i < 1000; ++i) { hs_scan(); hs_disconnect(); }
    assert(g_queue.size() <= 32);
    assert(hs_power(0) == 0 && g_queue.size() <= 32 && g_queue.back().cmd == Cmd::PowerOff);
    g_queue.clear();
    assert(hs_power(0) == 0);
    assert(hs_power(1) == 0 && g_queue.back().cmd == Cmd::PowerOn);
    assert(access(g_onFile.c_str(), F_OK) == 0);
    std::thread on([] { for (int i = 0; i < 100; ++i) hs_power(1); });
    std::thread off([] { for (int i = 0; i < 100; ++i) hs_power(0); });
    on.join(); off.join();
    assert((access(g_onFile.c_str(), F_OK) == 0) == (g_queue.back().cmd == Cmd::PowerOn));
    g_queue.clear();
    const BdAddr peer{1, 2, 3, 4, 5, 6}, other{6, 5, 4, 3, 2, 1};
    g_queue.push_back({Cmd::Forget, other});
    g_queue.push_back({Cmd::PowerOff});
    g_queue.push_back({Cmd::PowerOn});
    g_queue.push_back({Cmd::Connect, other});
    auto requests = takeSessionRequests(&peer);
    assert(requests.stop && !requests.disconnect && requests.forget.size() == 1);
    assert(g_queue.size() == 3 && g_queue.front().cmd == Cmd::PowerOff);
    g_queue.pop_front(); // run() executes off, then on, then connect
    assert(g_queue.front().cmd == Cmd::PowerOn); g_queue.pop_front();
    assert(g_queue.front().cmd == Cmd::Connect && g_queue.front().addr == other);
    g_queue.clear();
    g_queue.push_back({Cmd::Disconnect}); g_queue.push_back({Cmd::Connect, other});
    requests = takeSessionRequests(&peer);
    assert(requests.disconnect && requests.stop && g_queue.front().cmd == Cmd::Connect);
    g_queue.clear();
    assert(hs_power(1) == 0);
    g_queue.clear();
    shutdownOnAccept = true;
    assert(hs_power(0) == 0 && g_shutdown.load());
    shutdownOnAccept = false;
    assert(access(g_onFile.c_str(), F_OK) != 0); // Accepted user off persists despite shutdown.
    g_shutdown = false;g_queue.clear();
    assert(hs_power(1) == 0);
    g_shutdown = true;
    assert(hs_scan() == -1 && hs_power(1) == -1);
    // Shutdown must preserve the saved power preference.
    const bool enabled = access(g_onFile.c_str(), F_OK) == 0;
    assert(queue(Cmd::PowerOff) == 0 && g_queue.size() == 1);
    assert((access(g_onFile.c_str(), F_OK) == 0) == enabled);
    unlink(g_onFile.c_str()); rmdir(directory); g_queue.clear(); g_shutdown = false;
}
static void reconnectPreference()
{
    char directory[] = "/tmp/w4-bt-last-XXXXXX"; assert(mkdtemp(directory));
    g_lastFile = std::string(directory) + "/last";
    BdAddr peer{1, 2, 3, 4, 5, 6}, loaded{};
    bool disconnected = true;
    assert(!loadLast(loaded, disconnected) && !disconnected); // Legacy first-bond fallback.
    saveLast(&peer, false);
    assert(loadLast(loaded, disconnected) && loaded == peer && !disconnected);
    saveLast(nullptr, true);
    assert(!loadLast(loaded, disconnected) && disconnected); // Survives a fresh load on power-on.
    saveLast(&peer, false);
    assert(loadLast(loaded, disconnected) && loaded == peer && !disconnected);
    saveLast(nullptr, false);
    assert(!loadLast(loaded, disconnected) && !disconnected);
    rmdir(directory);
    Snapshot snap;
    snap.pps = 100; snap.queueMs = 50; snap.delayReport = 200;
    snap.micFrames = 20; snap.micErrors = 3; snap.decodeUs = 4;
    clearTelemetry(snap);
    assert(snap.pps == 0 && snap.queueMs == 0 && snap.delayReport == -1);
    assert(snap.micFrames == 0 && snap.micErrors == 0 && snap.decodeUs == 0);
}
static void conflictingConnectRetry()
{
    struct Stack
    {
        bool linked = true, keepConflict = false;
        std::string peer = "old peer";
        int disconnects = 0, waits = 0, pages = 0, adoptions = 0;
        std::function<void()> onWait;
        bool linkUp() const { return linked; }
        std::string peerAddress() const { return peer; }
        bool adoptIncoming() { ++adoptions; return true; }
        void disconnect() { ++disconnects; linked = keepConflict; }
        bool connectTo(const BdAddr&) { ++pages; return true; }
        bool wait(const std::function<bool()>& done, unsigned ms, bool stopOnLoss)
        {
            assert(ms == 2000 && !stopOnLoss);
            ++waits;
            if (onWait) onWait();
            return done();
        }
    };
    const BdAddr target{1, 2, 3, 4, 5, 6};
    Stack cleared;
    assert(connectHeadset(cleared, target, 3, [] { return false; }));
    assert(cleared.disconnects == 1 && cleared.waits == 1 && cleared.pages == 1);
    Stack busy; busy.keepConflict = true;
    assert(!connectHeadset(busy, target, 3, [] { return false; }));
    assert(busy.disconnects == 3 && busy.waits == 3 && busy.pages == 0);
    Stack incoming;
    incoming.onWait = [&] { incoming.linked = true; incoming.peer = addressString(target); };
    assert(connectHeadset(incoming, target, 3, [] { return false; }));
    assert(incoming.adoptions == 1 && incoming.pages == 0 && incoming.waits == 1);
    Stack cancelled;
    bool pending = false;
    cancelled.onWait = [&] { pending = true; };
    assert(!connectHeadset(cancelled, target, 3, [&] { return pending; }));
    assert(cancelled.waits == 1 && cancelled.pages == 0);
}
static void cancelledHfpRetry()
{
    BtHfpRetry retry;
    retry.failure(true);
    assert(retry.attempts == 0 && !retry.failed);
    retry.failure(false);
    assert(retry.attempts == 1 && retry.failed);
}
int main()
{
    corePorts(); independentCallClock(); burstyCaptureClock(); orderedBoundedRequests(); reconnectPreference(); conflictingConnectRetry(); cancelledHfpRetry();
    puts("PASS: independent call clock, bursty capture without silence/trim, bounded ordered requests, cancelled HFP retry");
}
