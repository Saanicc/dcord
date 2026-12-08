// SPDX-License-Identifier: AGPL-3.0-or-later
// The Bluetooth headset (headset.h): one thread owns the USB adapter and BlueV's stack
// (third_party/bluev). A session: connect (or adopt a headset that dialled in), A2DP with
// the game's sound plus the call, and on AirPods their own mic stream during calls.
#include "headset.h"
#include "app_path.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <optional>
#include <pthread.h>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <vector>

#include "audio_clock.hpp"
#include "hfp_retry.hpp"
#include "call_mix.h"
#include "headset_volume.h"
#include "profile.h"
#include "aacp_mic.hpp"
#include "hfp_ag.hpp"
#include "core/audio/a2dp_session.hpp"
#include "core/audio/a2dp_streamer.hpp"
#include "core/audio/avrcp.hpp"
#include "core/bluetooth/address.hpp"
#include "core/bluetooth/bt_stack.hpp"
#include "core/bluetooth/usb_hci_transport.hpp"
#include "core/hfp/iso.hpp"
#include "core/ports/clock.hpp"
#include "core/ports/log.hpp"
#include "platform/posix/file_bond_store.hpp"
#include "platform/posix/file_firmware_store.hpp"
#include "platform/ps5/ps5_usb_directory.hpp"
#include "platform/ps5/ugen_device.hpp"

extern "C" {
#include "broadcast.h"
#include "game_audio.h"
#include "log.h"
#include "prefs.h"
#include "voice.h"
#include "voice_audio.h"
}

using namespace bluev;

namespace
{

constexpr int kScanMs = 30000;
constexpr int kMicSilentLimit = 30; // seconds without a mic frame before the mic counts as failed

thread_local bool g_quietAdapterLogs = false;

struct CoreLog final : ILogSink
{
    void line(const char* text) override
    {
        if (!g_quietAdapterLogs) LOG("bt: %s", text);
    }
    void notify(const char* text) override
    {
        if (!g_quietAdapterLogs) LOG("bt: %s", text);
    }
};

// The headset's share of the game sound: the core's one capture (game_audio.h) shared with
// Go Live. Opening and closing it is the owner's business (it counts the holders and heals
// the capture itself): read says -1 while the capture is down, as the capture itself did.
class SharedGame final : public IAudioSource
{
  public:
    void acquire()
    {
        if (m_id < 0)
        {
            m_id = ga_acquire_headset();
        }
    }
    void release()
    {
        if (m_id >= 0)
        {
            ga_release(m_id);
        }
        m_id = -1;
    }
    bool live() const
    {
        return m_id >= 0 && ga_live();
    }
    int read(float* buffer, std::uint32_t maxBytes) override
    {
        return m_id < 0 ? -1 : ga_read(m_id, buffer, maxBytes);
    }
    bool restart() override // the owner reopens it by itself; true once it is open
    {
        return live();
    }
    long overruns() override
    {
        return 0;
    }

  private:
    int m_id = -1;
};

// The game's sound with the call mixed in, while the headset is the call's device.
class MixSource final : public IAudioSource
{
  public:
    explicit MixSource(IAudioSource& game) : m_game(game)
    {
    }
    bool call = false;

    int read(float* buffer, std::uint32_t maxBytes) override
    {
        // Only the selected Output plays the game. -1 puts the streamer on clocked silence (the
        // link stays up for the mic); restart() below brings the capture back within 0.5 s.
        // ponytail: up to 0.5 s to resume after the picker lands here, no extra wake-up path.
        if (!vau_ext_selected_out(VAU_EXT_BT))
            return -1;
        int n = m_game.read(buffer, maxBytes);
        const auto now = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        const int frames = m_audioClock.frames(now, n > 0 ? n / 8 : n, static_cast<int>(maxBytes / 8));
        if (call && n <= 0)
        {
            n = frames * 8;
            std::fill_n(buffer, frames * 2, 0.0f);
        }
        if (!call)
        {
            m_callMix.reset();
            if (n > 0) // drop any call tail, so the next call starts without it
            {
                m_pcm.resize(static_cast<std::size_t>(n) / 4);
                vau_ext_playback(VAU_EXT_BT, m_pcm.data(), m_pcm.size() / 2);
            }
        }
        else if (n > 0)
        {
            const std::size_t frames = static_cast<std::size_t>(n) / 8;
            m_pcm.assign(frames * 2, 0);
            const auto dequeued = vau_ext_playback(VAU_EXT_BT, m_pcm.data(), frames);
            for (std::size_t i = 0; i < dequeued * 2; ++i)
                m_callLevel.add(m_pcm[i] / 32768.0);
            m_callMix.process(buffer, m_pcm.data(), frames);
        }
        if (n > 0)
        {
            const int volume = prefs_get("headset_volume");
            const float previousGain = m_volume.started ? m_volume.gain : headset_volume_gain(volume);
            headset_volume_apply_float(&m_volume, buffer, static_cast<std::size_t>(n) / 8, 2,
                                       volume);
            if (call)
            {
                for (int i = 0; i < n / 4; ++i) m_mixedLevel.add(buffer[i]);
                m_gainMin = std::min(m_gainMin, std::min(previousGain, m_volume.gain));
                m_gainMax = std::max(m_gainMax, std::max(previousGain, m_volume.gain));
            }
        }
        if (call)
        {
            if (!m_levelSince) m_levelSince = now;
            if (now - m_levelSince >= 10000000)
            {
                LOG("bt: call mix: dequeued %llu samples peak %.1f RMS %.1f dBFS, "
                    "final %llu samples peak %.1f RMS %.1f dBFS, headset gain %.4f..%.4f",
                    static_cast<unsigned long long>(m_callLevel.samples), m_callLevel.peakDb(), m_callLevel.rmsDb(),
                    static_cast<unsigned long long>(m_mixedLevel.samples), m_mixedLevel.peakDb(), m_mixedLevel.rmsDb(),
                    m_mixedLevel.samples ? m_gainMin : 0, m_gainMax);
                resetLevels();
                m_levelSince = now;
            }
        }
        else
        {
            resetLevels();
            m_levelSince = 0;
        }
        return n;
    }
    bool restart() override
    {
        return vau_ext_selected_out(VAU_EXT_BT) && (call || m_game.restart());
    }
    long overruns() override
    {
        return m_game.overruns();
    }

  private:
    struct Level
    {
        double peak = 0, squares = 0;
        std::uint64_t samples = 0;
        void add(double sample)
        {
            peak = std::max(peak, std::abs(sample));
            squares += sample * sample;
            ++samples;
        }
        static double db(double level) { return level > 0 ? 20 * std::log10(level) : -INFINITY; }
        double peakDb() const { return db(peak); }
        double rmsDb() const { return db(samples ? std::sqrt(squares / samples) : 0); }
    };
    void resetLevels()
    {
        m_callLevel = {};
        m_mixedLevel = {};
        m_gainMin = 1;
        m_gainMax = 0;
    }
    Level m_callLevel, m_mixedLevel;
    std::int64_t m_levelSince = 0;
    float m_gainMin = 1, m_gainMax = 0;
    BtAudioClock m_audioClock;
    IAudioSource& m_game;
    CallMix m_callMix;
    headset_volume m_volume{};
    std::vector<std::int16_t> m_pcm;
};

enum class Cmd
{
    PowerOn,
    PowerOff,
    Scan,
    Connect,
    Disconnect,
    Forget
};

struct Request
{
    Cmd cmd;
    BdAddr addr{};
};

// What /api/bt/state shows; written by the radio thread under g_mu.
struct Snapshot
{
    bool on = false;
    std::string state = "off", message, adapter;
    std::string name, addr, route, mic = "off";
    bool airpods = false; // it has Apple's mic stream: Call mode's High quality
    int pps = 0, queueMs = 0, delayReport = -1; // tenths of a ms, the headset's own
    long micFrames = 0, micErrors = 0;
    double decodeUs = 0;
    std::vector<BtDevice> devices;
    std::vector<BondEntry> bonds;
};

std::mutex g_mu;
std::deque<Request> g_queue;
Snapshot g_snap;
bool g_started = false;
std::atomic<bool> g_shutdown{false};
std::atomic<bool> g_shutdownDone{false};
std::string g_onFile; // exists while Bluetooth is on: on again at the next start
std::string g_lastFile; // last headset address, or explicit disconnect intent

void clearTelemetry(Snapshot& snap)
{
    snap.pps = snap.queueMs = 0;
    snap.delayReport = -1;
    snap.micFrames = snap.micErrors = 0;
    snap.decodeUs = 0;
}

bool loadLast(BdAddr& peer, bool& disconnected)
{
    disconnected = false;
    FILE* f = std::fopen(g_lastFile.c_str(), "r");
    if (!f) return false;
    char text[32] = {};
    const bool read = std::fgets(text, sizeof text, f) != nullptr;
    std::fclose(f);
    text[std::strcspn(text, "\r\n")] = 0;
    disconnected = read && std::strcmp(text, "disconnected") == 0;
    return read && parseAddress(text, peer);
}

void saveLast(const BdAddr* peer, bool disconnected)
{
    if (!peer && !disconnected)
    {
        std::remove(g_lastFile.c_str());
        return;
    }
    if (FILE* f = std::fopen(g_lastFile.c_str(), "w"))
    {
        std::fputs(peer ? addressString(*peer).c_str() : "disconnected", f);
        std::fclose(f);
    }
}

struct SessionRequests
{
    std::vector<BdAddr> forget;
    bool disconnect = false, stop = false;
};

SessionRequests takeSessionRequests(const BdAddr* peer)
{
    SessionRequests result;
    std::lock_guard<std::mutex> lock(g_mu);
    while (!g_queue.empty())
    {
        const auto& request = g_queue.front();
        if (request.cmd == Cmd::PowerOff ||
            (request.cmd == Cmd::Connect && (!peer || request.addr != *peer)))
        {
            result.stop = true; // run() owns this command and every later command
            break;
        }
        if (request.cmd == Cmd::Disconnect)
        {
            result.disconnect = result.stop = true;
            g_queue.pop_front();
            break;
        }
        if (request.cmd == Cmd::Forget && (!peer || request.addr != *peer)) result.forget.push_back(request.addr);
        g_queue.pop_front();
    }
    return result;
}

// A quick refusal gets up to three tries; an unanswered page uses the caller's
// attempt limit. A conflicting incoming ACL shares this same bounded budget.
template <class Stack, class Pending>
bool connectHeadset(Stack& bt, const BdAddr& addr, int attempts, Pending pending)
{
    for (int attempt = 0; attempt < 3; attempt++)
    {
        if (pending()) return false;
        if (bt.linkUp())
        {
            if (bt.peerAddress() == addressString(addr)) return bt.adoptIncoming();
            // Cleanup may preserve a new incoming ACL. Resolve it here, within
            // this request's retry budget, rather than requeueing a busy loop.
            bt.disconnect();
            bt.wait([&] { return pending(); }, 2000, false);
            if (pending()) return false;
            if (bt.linkUp())
            {
                if (bt.peerAddress() == addressString(addr)) return bt.adoptIncoming();
                continue;
            }
        }
        const auto began = std::chrono::steady_clock::now();
        if (bt.connectTo(addr))
        {
            return true;
        }
        const bool answered = std::chrono::steady_clock::now() - began < std::chrono::seconds(12);
        if (attempt + 1 >= attempts && !answered)
        {
            return false;
        }
        bt.wait([&] { return pending() || bt.linkUp(); }, 2000, false);
    }
    return false;
}

// Resolve each console firmware read, including after reinstall or a late app mount.
#ifdef __PROSPERO__
class AppFirmwareStore final : public bluev::IFirmwareStore
{
  public:
    explicit AppFirmwareStore(std::string) {}
    bool read(const std::string& name, std::vector<std::uint8_t>& out) override
    {
        bluev::FileFirmwareStore files(app_file("firmware"));
        return files.read(name, out);
    }
    std::string location() const override { return app_file("firmware"); }
};
#else
using AppFirmwareStore = bluev::FileFirmwareStore;
#endif

class Radio
{
  public:
    Radio(std::string bondDir, std::string firmwareDir)
        : m_bonds(std::move(bondDir)), m_firmware(std::move(firmwareDir)),
          m_transport(m_device, m_clock, kConsoleBluetoothNode), m_bt(m_transport, m_bonds, m_usb, m_firmware, m_clock),
          m_a2dp(m_bt, m_clock), m_avrcp(m_bt), m_mix(m_game),
          m_streamer(m_bt, m_a2dp, m_mix, m_clock,
                     [](int, int queueMs, int pps, long) {
                         std::lock_guard<std::mutex> lock(g_mu);
                         g_snap.pps = pps;
                         g_snap.queueMs = queueMs;
                     }),
          m_mic(m_bt, [](const std::int16_t* pcm, int n) {
              if (vau_ext_selected_in(VAU_EXT_BT))
              {
                  vau_ext_mic(VAU_EXT_BT, pcm, static_cast<std::size_t>(n));
              }
          })
    {
    }

    void run()
    {
        m_bt.setCancel([] { return g_shutdown.load(); });
        for (;;)
        {
            updateCall(); // retain per-call retry limits even between headset sessions
            Request r;
            if (take(r))
            {
                handle(r);
                if (r.cmd == Cmd::PowerOff && g_shutdown.load())
                {
                    g_shutdownDone.store(true);
                    return;
                }
                continue;
            }
            if (!m_on)
            {
                if (m_requestedOn && std::chrono::steady_clock::now() >= m_retryAt)
                {
                    powerOn(true);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                continue;
            }
            if (!m_bt.poll(200))
            {
                adapterDisconnected();
                continue;
            }
            if (m_bt.linkUp()) // a paired headset dialled in
            {
                session(nullptr);
            }
        }
    }

  private:
    static bool pending()
    {
        std::lock_guard<std::mutex> lock(g_mu);
        return !g_queue.empty();
    }
    static bool take(Request& r)
    {
        std::lock_guard<std::mutex> lock(g_mu);
        if (g_queue.empty())
        {
            return false;
        }
        r = g_queue.front();
        g_queue.pop_front();
        return true;
    }

    void publish(const char* state, const char* message)
    {
        std::lock_guard<std::mutex> lock(g_mu);
        g_snap.on = m_on;
        g_snap.state = state;
        g_snap.message = message;
        g_snap.adapter = m_adapterName;
        if (m_on)
        {
            g_snap.devices = m_bt.devices();
            g_snap.bonds = m_bt.bonds();
        }
    }

    void handle(const Request& r)
    {
        switch (r.cmd)
        {
        case Cmd::PowerOn:
            m_requestedOn = true;
            powerOn();
            break;
        case Cmd::PowerOff:
            m_bt.setCancel({}); // cleanup owns its bounded teardown waits
            powerOff();
            m_bt.setCancel([] { return g_shutdown.load(); });
            break;
        case Cmd::Scan:
            if (!m_on)
            {
                break;
            }
            publish("scanning", "looking for headsets");
            m_bt.scan(kScanMs);
            publish("idle", "scan finished");
            break;
        case Cmd::Connect:
            if (m_on)
            {
                setLast(&r.addr);
                session(&r.addr);
            }
            break;
        case Cmd::Disconnect:
            setLast(nullptr, true); // no session to end, but the user does not want this headset back
            break;
        case Cmd::Forget:
            if (m_on)
            {
                if (m_haveLast && m_last == r.addr)
                {
                    setLast(nullptr);
                }
                m_bt.forget(r.addr);
                publish("idle", "forgotten");
            }
            break;
        }
    }

    // The first USB Bluetooth adapter (class e0/01/01); the console's own chip is never used.
    void powerOn(bool retry = false)
    {
        if (m_on)
        {
            return;
        }
        std::string node;
        for (const UsbDevice& d : m_usb.adapters())
        {
            if (d.deviceClass == 0xe0 && d.subClass == 0x01 && d.protocol == 0x01)
            {
                node = d.node;
                m_adapterName = d.product;
                if (!retry) LOG("bt: adapter %04x:%04x %s", d.vid, d.pid, d.product.c_str());
                break;
            }
        }
        if (node.empty())
        {
            adapterWaiting("No Bluetooth adapter on USB; waiting for one.");
            return;
        }
        m_bt.useAdapter(node);
        g_quietAdapterLogs = retry;
        const bool started = m_bt.start();
        g_quietAdapterLogs = false;
        if (!started)
        {
            adapterWaiting(m_bt.startError().empty() ? "The adapter did not start; retrying." : m_bt.startError().c_str());
            return;
        }
        if (g_shutdown.load()) { m_bt.setCancel({}); m_bt.stop(); return; }
        listen();
        m_on = true;
        publish("idle", "ready");
        // AirPods only call back the host they last used, and not after it dropped them: call
        // the paired headset. ponytail: the first pairing; the last used one when several matter.
        m_haveLast = loadLast(m_last, m_disconnected);
        const std::vector<BondEntry> bonds = m_bt.bonds();
        const bool lastBonded = m_haveLast && std::any_of(bonds.begin(), bonds.end(),
                                                          [&](const BondEntry& b) { return b.peer == m_last; });
        if (pending() || m_disconnected) return; // PowerOff/shutdown or a new pick wins over auto-reconnect.
        if (lastBonded)
        {
            session(&m_last, 1);
        }
        else if (!bonds.empty())
        {
            session(&bonds.front().peer, 1);
        }
    }

    void setLast(const BdAddr* peer, bool disconnected = false)
    {
        m_haveLast = peer != nullptr;
        m_disconnected = disconnected;
        if (peer) m_last = *peer;
        saveLast(peer, disconnected);
    }

    void adapterWaiting(const char* why)
    {
        m_retryAt = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        publish("off", why);
    }

    void adapterDisconnected()
    {
        // Closing a failed transport must not cancel the user's power request.
        closeAdapter();
        adapterWaiting("Bluetooth adapter disconnected; waiting for it.");
    }

    void powerOff()
    {
        m_requestedOn = false;
        closeAdapter();
        publish("off", "adapter off");
    }

    void closeAdapter()
    {
        if (!m_on)
        {
            return;
        }
        m_bt.setTick(nullptr);
        m_bt.stop();
        m_on = false;
    }

    bool connect(const BdAddr& addr, int attempts)
    {
        return connectHeadset(m_bt, addr, attempts, [] { return pending() || g_shutdown.load(); });
    }

    // Ready for a headset that dials in: A2DP, AVRCP and hands-free.
    void listen()
    {
        m_a2dp.reset();
        m_a2dp.listen();
        m_avrcp.reset();
        m_avrcp.listen();
        m_hfp.reset();
        m_hfp.listen();
    }

    void route(const char* route, const char* mic)
    {
        std::lock_guard<std::mutex> lock(g_mu);
        g_snap.route = route;
        g_snap.mic = mic;
    }

    // Music mode (A2DP: the game and the call), and hands-free for as long as a call needs
    // it (tick decides), then music again.
    // attempts: 1 when the adapter comes on and calls the paired headset (it may be in its case).
    void session(const BdAddr* addr, int attempts = 3, bool recoverSwitch = true)
    {
        BdAddr peer{};
        const BdAddr target = addr ? *addr : BdAddr{};
        std::string name;
        bool reconnect = false;
        {
            std::lock_guard<std::mutex> lock(g_mu);
            clearTelemetry(g_snap);
        }
        publish("connecting", addr ? "connecting" : "a paired headset is connecting");
        const bool linked = (addr ? connect(*addr, attempts) : m_bt.adoptIncoming()) &&
                            (!addr || m_bt.peerAddress() == addressString(*addr));
        bool ok = linked && m_a2dp.start(addr != nullptr);
        // Link up but the stream did not start (AVDTP signalling timed out): once more.
        const bool retry = linked && !ok && addr && recoverSwitch;
        if (ok)
        {
            const bool known = parseAddress(m_bt.peerAddress().c_str(), peer);
            name = m_bt.peerName();
            // An incoming reconnect does not revoke the user's saved disconnect intent.
            if (known && !m_disconnected)
            {
                setLast(&peer);
            }
            if (!m_haveSessionPeer || !(m_lastSessionPeer == peer))
            {
                // A different headset: the previous one's hands-free attempts are not its own
                // (m_hfpRetry.failed and m_micFailed are recomputed from them below).
                m_hfpRetry.attempts = 0;
            }
            m_lastSessionPeer = peer;
            m_haveSessionPeer = true;
            // Preserve early SLC setup for the input owner (including Automatic).
            // Output-only connections must never initiate HFP. A later mic selection
            // can still set it up in handsFree(), outside the A2DP streaming loop.
            vau_ext_acquire(VAU_EXT_BT);
            updateCall();
            if (vau_ext_selected_in(VAU_EXT_BT))
            {
                const bool slc = m_hfp.slcUp() || m_hfp.connect();
                LOG("bt: early hands-free service level connection %s (A2DP unchanged)", slc ? "up" : "not up");
            }
            m_avrcp.start();
            m_game.acquire();
            const bool capturing = m_game.live();
            m_airpods = m_mic.open();
            {
                std::lock_guard<std::mutex> lock(g_mu);
                g_snap.name = m_bt.peerName();
                g_snap.addr = m_bt.peerAddress();
                g_snap.airpods = m_airpods;
            }
            route(m_airpods ? "airpods" : "a2dp", "off");
            updateCall();
            m_micFailed = m_wantSco = m_stopSession = m_resetA2dp = false;
            m_hfpRetry.failed = m_hfpRetry.attempts >= 2;
            m_resetIn = 0;
            vau_ext_app_mic(VAU_EXT_BT, m_hfpRetry.failed);
            publish("connected", "connected");
            m_bt.setTick([this] {
                m_avrcp.service();
                tick();
            });
            for (;;)
            {
                m_streamer.run(capturing || m_mix.call);
                if (m_a2dp.peerReleased() && !m_stopSession && !m_wantSco && !m_resetA2dp && m_bt.linkUp())
                {
                    if (m_a2dp.resumeAfterPeerClose()) continue;
                }
                if (m_stopSession || !m_bt.linkUp() || (!m_wantSco && !m_resetA2dp))
                {
                    break;
                }
                if (m_wantSco)
                {
                    const bool stopped = handsFree();
                    if (m_stopSession || !m_bt.linkUp())
                    {
                        reconnect = !m_stopSession && !m_bt.linkUp() && recoverSwitch;
                        break;
                    }
                    route(m_airpods ? "airpods" : "a2dp", m_hfpRetry.failed ? "console" : m_micFailed ? "failed" : "off");
                    if (!stopped)
                    {
                        // SLC/codec failure: resume the same media channel. No
                        // AVDTP stop/reset/reconnect is needed or safe here.
                        m_resetA2dp = false;
                        m_resetIn = 0;
                        m_a2dp.requestStop(false);
                        continue;
                    }
                }
                else
                {
                    LOG("bt: the music stream set up again after the AirPods mic started or stopped");
                    m_a2dp.stop();
                }
                m_resetA2dp = false;
                m_a2dp.reset();
                m_a2dp.listen();
                if (!m_a2dp.start(true))
                {
                    break;
                }
            }
            m_bt.setTick(nullptr);
            // Not asked for by the user (Disconnect, PowerOff, switch): the link or stream
            // ended on its own. ponytail: one redial, no backoff.
            if (!m_stopSession && recoverSwitch)
            {
                reconnect = true;
            }
        }
        m_mic.close();
        releaseExt();
        m_hfpRetry.failed = false;
        m_avrcp.stop();
        m_a2dp.stop();
        m_game.release(); // Go Live keeps the capture if it holds it too
        m_bt.disconnect();
        if (bt_profile_reset_after_disconnect(m_bt.linkUp())) listen();
        {
            std::lock_guard<std::mutex> lock(g_mu);
            g_snap.name.clear();
            g_snap.addr.clear();
            g_snap.route.clear();
            g_snap.airpods = false;
            g_snap.mic = "off";
            clearTelemetry(g_snap);
        }
        if (m_transport.failed())
        {
            adapterDisconnected();
            return;
        }
        publish("idle", ok              ? "disconnected"
                        : attempts == 1 ? "the paired headset did not answer"
                                        : "Could not connect. Is the headset on and close by?");
        // A request waiting (quit, another headset, Disconnect) wins over a redial or retry.
        if (pending())
        {
            return;
        }
        if (reconnect && m_on)
        {
            // Incoming reconnects are also accepted by run()/connect(). Page
            // once after a switch-time drop; never recurse on another failure.
            // The per-call HFP attempt count survives this new ACL connection.
            LOG("bt: link lost, reconnecting to %s once", name.c_str());
            session(m_bt.linkUp() ? nullptr : &peer, 1, false);
        }
        else if (retry && m_on)
        {
            LOG("bt: headset linked but the stream did not start; trying once more");
            m_bt.wait([this] { return pending() || m_bt.linkUp(); }, 2000, false);
            if (!pending()) session(&target, 1, false);
        }
    }

    // A call on the hands-free link: the headset's mic to the call, the game and the call
    // to the headset, until the call ends (or the session does).
    bool handsFree()
    {
        if (!m_wantSco || m_stopSession || g_shutdown.load()) return false;
        bool stopped = false;
        int codec = 0;
        if (m_hfp.slcUp() || m_hfp.connect())
        {
            codec = m_hfp.openAudio(true, [this, &stopped] {
                if (!m_wantSco || m_stopSession)
                {
                    return false;
                }
                m_mic.stop();
                m_a2dp.stop();
                stopped = true;
                return m_bt.linkUp() && m_wantSco && !m_stopSession;
            });
        }
        std::optional<HfpVoice> voice;
        if (codec != 0)
        {
            voice.emplace(codec == 2, m_bt.scoHandle());
            if (!voice->ready())
            {
                m_hfp.closeAudio();
                codec = m_hfp.openAudio(false, [this] { return m_wantSco && !m_stopSession; });
                if (codec != 0) voice.emplace(false, m_bt.scoHandle());
            }
        }
        if (codec == 0 || !g_iso.start || !g_iso.start())
        {
            if (m_bt.linkUp())
            {
                LOG("bt: hands-free did not start: %s; call playback on A2DP, console/app mic%s",
                    stopped ? "restoring A2DP" : "keeping A2DP", vau_app_connected() ? "" : " (app not connected)");
            }
            else
            {
                LOG("bt: hands-free did not start: headset link lost; releasing Bluetooth call route for reconnect");
            }
            m_hfp.closeAudio();
            const bool cancelled = !m_wantSco || m_stopSession || g_shutdown.load();
            m_hfpRetry.failure(cancelled);
            m_wantSco = false;
            vau_ext_app_mic(VAU_EXT_BT, m_hfpRetry.failed);
            route("a2dp", m_hfpRetry.failed ? "console" : "off");
            return stopped;
        }
        ++m_hfpRetry.attempts;
        vau_ext_app_mic(VAU_EXT_BT, 0);
        route("hands-free", codec == 2 ? "mSBC" : "CVSD");
        m_hfpMix.reset();
        BtAudioClock audioClock;
        std::vector<float> rec(4096), mono;
        std::vector<std::int16_t> call;
        std::uint8_t in[4096];
        const auto mic = [](const std::int16_t* pcm, int n) {
            if (vau_ext_selected_in(VAU_EXT_BT))
            {
                vau_ext_mic(VAU_EXT_BT, pcm, static_cast<std::size_t>(n));
            }
        };
        while (m_bt.linkUp() && m_wantSco && !m_stopSession && !g_shutdown.load())
        {
            m_bt.poll(2);
            if (m_bt.scoHandle() == 0 || (g_iso.healthy && !g_iso.healthy()))
            {
                m_hfpRetry.failed = true;
                m_wantSco = false;
                vau_ext_app_mic(VAU_EXT_BT, 1);
                route("a2dp", "console");
                break;
            }
            const bool output = vau_ext_selected_out(VAU_EXT_BT) != 0;
            const int got = output ? m_game.read(rec.data(), static_cast<std::uint32_t>(rec.size() * sizeof(float))) : 0;
            const auto now = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            const std::size_t frames = output ? static_cast<std::size_t>(audioClock.frames(
                now, got > 0 ? got / 8 : got, static_cast<int>(rec.size() / 2))) : 0;
            if (got <= 0) std::fill_n(rec.data(), frames * 2, 0.0f);
            if (frames > 0)
            {
                call.assign(frames * 2, 0);
                vau_ext_playback(VAU_EXT_BT, call.data(), frames);
                m_hfpMix.process(rec.data(), call.data(), frames);
                mono.resize(frames);
                for (std::size_t i = 0; i < frames; i++)
                {
                    mono[i] = 0.5f * (rec[2 * i] + rec[2 * i + 1]);
                }
                voice->play(mono.data(), static_cast<int>(frames));
            }
            // Clocked silence keeps SCO and the mic alive without output/game capture.
            voice->pump(output);
            const int n = g_iso.read(in, sizeof in);
            if (n > 0)
            {
                voice->receive(in, n, mic);
            }
        }
        LOG("bt: hands-free ended: %ld frames from the headset", voice->frames());
        g_iso.stop();
        m_hfp.closeAudio();
        return stopped;
    }

    void updateCall()
    {
        const bool active = voice_wanted() != 0;
        if (active != m_callActive)
        {
            m_callActive = active;
            m_hfpRetry.attempts = 0;
            m_hfpRetry.failed = false;
            vau_ext_app_mic(VAU_EXT_BT, 0);
        }
    }

    void releaseExt()
    {
        m_mix.call = false;
        vau_ext_release(VAU_EXT_BT);
    }

    // Once a second while connected: requests, who owns the call's audio, the mic.
    void tick()
    {
        // Disconnect and PowerOff end a live session. A Connect to another headset is a switch:
        // it ends this session and stays queued for run(). Forget is allowed only for
        // inactive peers. Connect to this headset, Scan and PowerOn are dropped.
        const auto requests = takeSessionRequests(m_haveSessionPeer ? &m_lastSessionPeer : nullptr);
        const auto& forget = requests.forget;
        for (const BdAddr& addr : forget)
        {
            if (m_haveLast && m_last == addr) setLast(nullptr);
            m_bt.forget(addr); // Bond I/O must stay outside g_mu.
        }
        if (!forget.empty())
        {
            const auto bonds = m_bt.bonds();
            std::lock_guard<std::mutex> lock(g_mu);
            g_snap.bonds = bonds; // Keep the live session's state and message.
        }
        if (requests.disconnect) setLast(nullptr, true);
        if (requests.stop)
        {
            m_stopSession = true;
            m_a2dp.requestStop();
        }
        // Availability survives directional overrides until releaseExt().
        vau_ext_acquire(VAU_EXT_BT);
        updateCall();
        const auto profile = bt_profile_decide(vau_ext_selected_out(VAU_EXT_BT),
                                               vau_ext_selected_in(VAU_EXT_BT), m_airpods,
                                               prefs_get("bt_handsfree") == 1, m_micFailed, m_callActive);
        m_mix.call = profile.call_playback;
        const bool needSco = profile.sco;
        if (needSco && !m_wantSco && !m_hfpRetry.failed && m_hfpRetry.attempts >= 2)
        {
            LOG("bt: hands-free retry limit reached for this call; A2DP playback with console/app mic");
            m_hfpRetry.failed = true;
            vau_ext_app_mic(VAU_EXT_BT, 1);
        }
        const bool sco = needSco && !m_hfpRetry.failed;
        if (sco && !m_wantSco)
        {
            m_wantSco = true;
            m_a2dp.requestStop(); // the music stream ends; session() opens hands-free
        }
        m_wantSco = sco;
        if (m_wantSco)
        {
            m_resetIn = 0; // hands-free sets up the music stream again anyway
            return;
        }
        // AirPods can leave one bud silent after their mic starts or stops until the music
        // stream is set up again (LibrePods resets A2DP 0.8 s after a start, and after a stop).
        if (m_resetIn > 0 && --m_resetIn == 0)
        {
            m_resetA2dp = true;
            m_a2dp.requestStop();
        }
        if (profile.aacp && !m_mic.running() && !m_micFailed && !m_hfpRetry.failed)
        {
            m_mic.start();
            m_resetIn = 1;
        }
        else if (m_mic.running() && !profile.aacp)
        {
            m_mic.stop();
            m_resetIn = 1;
        }
        if (m_mic.silentSeconds() >= kMicSilentLimit)
        {
            LOG("bt: no AirPods mic audio for %d s: the mic counts as failed, hands-free takes over", kMicSilentLimit);
            m_micFailed = true;
            m_mic.stop();
        }
        std::lock_guard<std::mutex> lock(g_mu);
        g_snap.mic = m_hfpRetry.failed ? "console" : m_micFailed ? "failed" : m_mic.running() ? "on" : "off";
        g_snap.micFrames = m_mic.frames();
        g_snap.micErrors = m_mic.errors();
        g_snap.decodeUs = m_mic.decodeUs();
        g_snap.delayReport = m_a2dp.delayReport();
    }

    UgenDevice m_device;
    SystemClock m_clock;
    Ps5UsbDirectory m_usb;
    FileBondStore m_bonds;
    AppFirmwareStore m_firmware;
    UsbHciTransport m_transport;
    BtStack m_bt;
    A2dpSession m_a2dp;
    Avrcp m_avrcp;
    SharedGame m_game;
    MixSource m_mix;
    CallMix m_hfpMix;
    A2dpStreamer m_streamer;
    AacpMic m_mic;
    HfpAg m_hfp{m_bt};
    bool m_requestedOn = false;
    std::chrono::steady_clock::time_point m_retryAt{};
    bool m_on = false, m_airpods = false, m_micFailed = false;
    BtHfpRetry m_hfpRetry;
    bool m_wantSco = false, m_stopSession = false;
    bool m_callActive = false;
    bool m_resetA2dp = false;
    BdAddr m_last{}, m_lastSessionPeer{};
    bool m_haveLast = false, m_haveSessionPeer = false, m_disconnected = false;
    int m_resetIn = 0; // ticks until the music stream is set up again (m_resetA2dp)
    std::string m_adapterName;
};

int queue(Cmd cmd, const char* addr = nullptr)
{
    Request r{cmd};
    if (addr != nullptr && !parseAddress(addr, r.addr))
    {
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_mu);
    if (!g_started)
    {
        return -1;
    }
    const bool shuttingDown = g_shutdown.load();
    if (shuttingDown && cmd != Cmd::PowerOff) return -1;
    if (cmd == Cmd::PowerOff && shuttingDown) g_queue.clear(); // shutdown cancels queued work
    if (!g_queue.empty() && g_queue.back().cmd == cmd && g_queue.back().addr == r.addr) return 0;
    if (g_queue.size() >= (cmd == Cmd::PowerOff ? 32u : 31u)) return -1;
    g_queue.push_back(r);
#ifdef BT_RADIO_TEST
    extern void btTestRequestAccepted();
    btTestRequestAccepted();
#endif
    if (cmd == Cmd::PowerOn)
    {
        if (FILE* f = std::fopen(g_onFile.c_str(), "w")) std::fclose(f);
    }
    else if (cmd == Cmd::PowerOff && !shuttingDown) std::remove(g_onFile.c_str());
    return 0;
}

} // namespace

extern "C" void hs_init(const char* data_dir, const char* firmware_dir)
{
    static CoreLog log;
    setLogSink(&log);
    std::string bonds = std::string(data_dir) + "/bt";
    mkdir(bonds.c_str(), 0700);
    g_onFile = bonds + "/on"; // before the radio thread reads them
    g_lastFile = bonds + "/last";
    // The radio lives as long as the core; its thread is never joined. The console's
    // default thread stack is too small for the stack and the decoder: 2 MB, as the
    // other threads set theirs.
    auto* radio = new Radio(bonds, firmware_dir);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 2 * 1024 * 1024);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t thread;
    const int r = pthread_create(
        &thread, &attr,
        [](void* p) -> void* {
            static_cast<Radio*>(p)->run();
            return nullptr;
        },
        radio);
    pthread_attr_destroy(&attr);
    if (r != 0)
    {
        LOG("bt: no radio thread (%d)", r);
        delete radio;
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_mu);
        g_started = true;
    }
    struct stat st;
    if (stat(g_onFile.c_str(), &st) == 0)
    {
        queue(Cmd::PowerOn);
    }
}

extern "C" int hs_power(int on)
{
    return queue(on ? Cmd::PowerOn : Cmd::PowerOff);
}

extern "C" void hs_shutdown(void)
{
    g_shutdown.store(true);
    if (queue(Cmd::PowerOff) != 0)
    {
        return;
    }
    for (int i = 0; i < 30; i++) // the session ends at its next tick (a second), then the adapter
    {
        {
            std::lock_guard<std::mutex> lock(g_mu);
            if (g_shutdownDone.load())
            {
                return;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    LOG("bt: the adapter did not close in 3 s");
}

extern "C" int hs_scan(void)
{
    return queue(Cmd::Scan);
}

extern "C" int hs_connect(const char* addr)
{
    return addr ? queue(Cmd::Connect, addr) : -1;
}

extern "C" int hs_disconnect(void)
{
    return queue(Cmd::Disconnect);
}

extern "C" int hs_forget(const char* addr)
{
    return addr ? queue(Cmd::Forget, addr) : -1;
}

extern "C" cJSON* hs_state_json(void)
{
    std::lock_guard<std::mutex> lock(g_mu);
    cJSON* o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "on", g_snap.on);
    struct stat st;
    cJSON_AddBoolToObject(o, "enabled", stat(g_onFile.c_str(), &st) == 0); // Settings' switch
    cJSON_AddStringToObject(o, "state", g_snap.state.c_str());
    cJSON_AddStringToObject(o, "message", g_snap.message.c_str());
    cJSON_AddStringToObject(o, "adapter", g_snap.adapter.c_str());
    if (!g_snap.addr.empty())
    {
        cJSON* h = cJSON_AddObjectToObject(o, "headset");
        cJSON_AddStringToObject(h, "name", g_snap.name.c_str());
        cJSON_AddStringToObject(h, "addr", g_snap.addr.c_str());
        cJSON_AddStringToObject(h, "route", g_snap.route.c_str());
        cJSON_AddBoolToObject(h, "airpods", g_snap.airpods);
        cJSON_AddStringToObject(h, "mic", g_snap.mic.c_str());
        cJSON_AddNumberToObject(h, "mic_frames", static_cast<double>(g_snap.micFrames));
        cJSON_AddNumberToObject(h, "mic_errors", static_cast<double>(g_snap.micErrors));
        cJSON_AddNumberToObject(h, "decode_us", g_snap.decodeUs);
        cJSON_AddNumberToObject(h, "packets_per_s", g_snap.pps);
        cJSON_AddNumberToObject(h, "queue_ms", g_snap.queueMs);
        // what the headset says it adds after our queue (-1: it does not say)
        cJSON_AddNumberToObject(h, "headset_delay_ms", g_snap.delayReport < 0 ? -1 : g_snap.delayReport / 10.0);
    }
    cJSON* list = cJSON_AddArrayToObject(o, "devices");
    for (const BondEntry& b : g_snap.bonds)
    {
        cJSON* d = cJSON_CreateObject();
        cJSON_AddStringToObject(d, "addr", addressString(b.peer).c_str());
        cJSON_AddStringToObject(d, "name", b.name.c_str());
        cJSON_AddBoolToObject(d, "paired", 1);
        cJSON_AddItemToArray(list, d);
    }
    for (const BtDevice& dev : g_snap.devices)
    {
        bool known = false;
        for (const BondEntry& b : g_snap.bonds)
        {
            known = known || b.peer == dev.address;
        }
        if (known)
        {
            continue;
        }
        cJSON* d = cJSON_CreateObject();
        cJSON_AddStringToObject(d, "addr", addressString(dev.address).c_str());
        cJSON_AddStringToObject(d, "name", dev.name.c_str());
        cJSON_AddBoolToObject(d, "paired", 0);
        cJSON_AddItemToArray(list, d);
    }
    return o;
}
