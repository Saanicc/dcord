// SPDX-License-Identifier: AGPL-3.0-or-later
// The shared game-sound capture (game_audio.h). One reader thread owns bluev::AvcapCapture;
// consumers (Bluetooth, USB headset, Go Live) get copies through bounded queues.
#include "game_audio.h"

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/audio/avcap_capture.hpp"

#ifdef GA_TEST
void gaTestLog(const char*, ...);
void gaTestTvCall();
void gaTestTvOffWait();
void gaTestTvDeferred();
void gaTestTvInitFailed();
void gaTestTvIdleWait(bool);
#define GA_LOG(...) gaTestLog(__VA_ARGS__)
extern "C" {
int sceAudioOutInit(void);
int sceAudioOutSetAllMute(int);
int data_tv_muted(const char*, int);
void notify_tv(int, const char*);
}
bool tvHeadsetOut();
bool tvPref();
std::string tvHeadsetName();
#else
#include "platform/ps5/avcap_library.hpp"
extern "C" {
#include "data_paths.h"
#include "log.h"
#include "notify.h"
#include "headset.h"
#include "usb_headset.h"
#include "prefs.h"
#include "voice_audio.h"
int sceAudioOutInit(void);
int sceAudioOutSetAllMute(int value);
}
#define GA_LOG(...) LOG(__VA_ARGS__)
#endif

namespace
{

using Clock = std::chrono::steady_clock;
#ifndef GA_TEST
bool tvHeadsetOut()
{
    return vau_ext_selected_out(VAU_EXT_BT) || vau_ext_selected_out(VAU_EXT_USB);
}
bool tvPref() { return prefs_get("mute_tv"); }
std::string tvHeadsetName()
{
    if (vau_ext_selected_out(VAU_EXT_BT))
    {
        cJSON* state = hs_state_json();
        const cJSON* headset = cJSON_GetObjectItemCaseSensitive(state, "headset");
        const char* name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(headset, "name"));
        std::string result = name && name[0] ? name : "headset";
        cJSON_Delete(state);
        return result;
    }
    if (vau_ext_selected_out(VAU_EXT_USB))
    {
        std::vector<usb_headset_device> devices(usb_headset_devices(nullptr, 0));
        usb_headset_devices(devices.data(), devices.size());
        for (const auto& device : devices)
            if (device.active_out && device.name[0]) return device.name;
    }
    return "headset";
}
#endif

constexpr int kSlots = 4;
constexpr int kRecordBytes = 0x2000;       // the most one capture read returns
constexpr std::size_t kQueueFrames = 24000; // 500 ms per consumer; older records are dropped

struct Options
{
    int backoffMs[4] = {500, 1000, 2000, 5000};
    int stallMs = 5000;  // records had been flowing and stopped
    int firstMs = 3000;  // the capture opened but no record has come yet (Initialize/Open/Start can succeed and stay silent)
    int verifyMs = 1000; // after a consumer let go while others stay: records must still arrive
    int pollMs = 3;
    int tvMarkerRetryMs = 30000; // retry a failed marker only after this delay or a wanted-state change
    int tvInitRetryMs = 1000; // audio service may still be starting
    int tvRecoveryMs = 15000; // startup recovery fallback when no app connects
    int closeWaitMs = 3000;
};

class GameAudio
{
#ifdef GA_TEST
    friend struct GameAudioTest;
#endif
  public:
    // prepare: loads the capture library (true when ready; tried again on every open)
    GameAudio(bluev::IAvcap2& library, std::function<bool()> prepare, Options options = Options())
        : m_capture(library), m_prepare(std::move(prepare)), m_options(options), m_thread([this] { loop(); })
    {
    }
    ~GameAudio()
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_quit = true;
        }
        m_wake.notify_all();
        m_thread.join();
    }

    // headset: a Bluetooth or USB-audio headset plays this sound (the TV is muted while one does)
    int acquire(bool headset = false)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (int i = 0; i < kSlots; i++)
        {
            if (!m_slot[i].used)
            {
                m_slot[i] = Slot();
                m_slot[i].used = true;
                m_slot[i].headset = headset;
                m_holders++;
                m_wake.notify_all();
                return i;
            }
        }
        return -1;
    }

    void release(int id)
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        if (id < 0 || id >= kSlots || !m_slot[id].used)
        {
            return;
        }
        m_slot[id] = Slot();
        m_holders--;
        if (m_holders > 0)
        {
            // someone stays: the capture must still be delivering after what this one did
            m_verifyAt = m_state == State::Open
                ? Clock::now() + std::chrono::milliseconds(m_options.verifyMs) : Clock::time_point();
            m_verifySeen = m_records;
            return;
        }
        m_wake.notify_all();
        // The last one out waits for a start still in flight and then for the cleanup: only Closed
        // (not merely "not open yet") says the capture is really gone. Bounded: a call that never
        // returns must not hold the caller for ever.
        if (!m_closed.wait_for(lock, std::chrono::milliseconds(m_options.closeWaitMs),
                               [this] { return m_state == State::Closed || m_holders > 0 || m_quit; }))
        {
            GA_LOG("game audio: still closing after %d ms", m_options.closeWaitMs);
        }
    }

    // stale_ms > 0: records older than that when read are thrown away (a consumer that stalled would
    // otherwise present old sound as current); *discontinuity says the sound read now does not follow
    // the sound read before (a drop, a discard, a reopened capture): the consumer starts clean.
    int read(int id, float* pcm, unsigned maxBytes, unsigned stale_ms = 0, int* discontinuity = nullptr)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (discontinuity)
        {
            *discontinuity = 0;
        }
        if (id < 0 || id >= kSlots || !m_slot[id].used)
        {
            return -1;
        }
        Slot& s = m_slot[id];
        if (m_state == State::Open)
        {
            s.active = Clock::now(); // there is game sound to play: the headset is playing it
        }
        if (stale_ms > 0)
        {
            const auto limit = Clock::now() - std::chrono::milliseconds(stale_ms);
            while (!s.queue.empty() && s.queue.front().at < limit)
            {
                s.frames -= (s.queue.front().data.size() - s.queue.front().offset) / 2;
                s.queue.pop_front();
                s.gap = true;
                s.stale++;
            }
        }
        if (s.queue.empty())
        {
            return m_state == State::Open ? 0 : -1;
        }
        Record& r = s.queue.front();
        const std::size_t have = r.data.size() - r.offset;                 // floats
        const std::size_t take = std::min<std::size_t>(have, (maxBytes / 8) * 2); // whole frames
        if (take == 0)
        {
            return 0;
        }
        if (discontinuity)
            *discontinuity = s.gap || (s.lastGeneration && s.lastGeneration != r.generation);
        s.gap = false;
        s.lastGeneration = r.generation;
        std::copy(r.data.begin() + static_cast<long>(r.offset), r.data.begin() + static_cast<long>(r.offset + take), pcm);
        r.offset += take;
        s.frames -= take / 2;
        if (r.offset >= r.data.size())
        {
            s.queue.pop_front();
        }
        return static_cast<int>(take * 4);
    }

    unsigned queued(int id, int* discontinuity = nullptr)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const bool valid = id >= 0 && id < kSlots && m_slot[id].used;
        if (valid && m_state == State::Open) m_slot[id].active = Clock::now();
        if (discontinuity) *discontinuity = valid && m_slot[id].gap;
        return valid ? static_cast<unsigned>(m_slot[id].frames) : 0;
    }

    // Startup only probes the marker; recovery happens on the reader thread later.
    void tvStart(const char* directory)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_tvDirectory = directory;
        const int marker = data_tv_muted(directory, -1);
        m_tvMuted = marker == 1;
        m_tvRecover = marker == 1;
        m_tvMayMuted = m_tvMuted;
        m_tvRecoverAt = Clock::now() + std::chrono::milliseconds(m_options.tvRecoveryMs);
        if (marker < 0) GA_LOG("tv audio: marker probe failed");
        m_wake.notify_all();
    }

    void tvAppReady()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_tvAppReady = true;
        m_wake.notify_all();
    }

    // Quit: unmute only if this run or a previous run may have muted the TV.
    void tvOff(bool final)
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        if (final)
        {
            m_tvOff = true;
            // Quit must finish its unmute before exit, without racing app audio startup.
            if (m_tvMayMuted)
            {
#ifdef GA_TEST
                gaTestTvOffWait();
#endif
                m_wake.wait_until(lock, m_tvRecoverAt, [this] { return m_tvAppReady; });
            }
        }
        tvMute(lock, true, final);
    }

    bool live()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_state == State::Open;
    }

    // For the tests.
    unsigned dropped(int id)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_slot[id].dropped;
    }
    unsigned opens()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_opens;
    }
    unsigned stale(int id)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_slot[id].stale;
    }

  private:
    enum class State { Closed, Opening, Open, Closing };
    struct Record
    {
        std::vector<float> data;
        std::size_t offset = 0;
        Clock::time_point at;
        unsigned generation = 0; // which opening of the capture it came from
    };
    struct Slot
    {
        bool used = false, headset = false;
        Clock::time_point active{}; // last read or queue check: the consumer is really playing it
        std::deque<Record> queue;
        std::size_t frames = 0;
        unsigned dropped = 0, stale = 0, lastGeneration = 0;
        bool gap = false; // the next record does not follow the last one read
    };

    // m_mutex held: a copy of one capture record for every consumer; a slow one loses its oldest.
    void fanOut(const float* data, std::size_t floats)
    {
        for (Slot& s : m_slot)
        {
            if (!s.used)
            {
                continue;
            }
            s.queue.push_back({std::vector<float>(data, data + floats), 0, Clock::now(), m_generation});
            s.frames += floats / 2;
            while (s.frames > kQueueFrames && s.queue.size() > 1)
            {
                s.frames -= (s.queue.front().data.size() - s.queue.front().offset) / 2;
                s.queue.pop_front();
                s.dropped++;
                s.gap = true; // what comes next is not adjacent to what was thrown away
            }
        }
    }

    // m_mutex held on entry and exit. Mutes the console's own output (the TV) while a headset
    // receives the sound and the pref is on. The capture is not affected (checked on hardware).
    void tvMute(std::unique_lock<std::mutex>& lock, bool off = false, bool final = false)
    {
        // Playing: a headset read the game sound in the last 250 ms (one that keeps its reader
        // after the user moved the output elsewhere stops reading). Muting is immediate; the
        // unmute waits 5 s without one, so switching between headsets (Bluetooth to the DAC,
        // a takeover, a reconnect) does not let the TV blip in between.
        if (m_tvDirectory.empty()) return;
        const Clock::time_point now = Clock::now();
        for (const Slot& s : m_slot)
        {
            if (s.used && s.headset && now - s.active < std::chrono::milliseconds(250))
            {
                m_tvPlayed = now;
            }
        }
        // Output on TV / Controller (or any non-headset route): no headset plays the game, so the
        // TV is unmuted at once; the 5 s delay only bridges a switch between headsets.
        const bool headsetOut = tvHeadsetOut();
        if (!headsetOut)
        {
            m_tvPlayed = Clock::time_point();
        }
        bool want = m_tvPlayed != Clock::time_point() && now - m_tvPlayed < std::chrono::seconds(5) &&
                    tvPref() && !m_tvOff;
        // Record quit intent even when AudioOut must wait for startup.
        if (off) m_tvOff = m_tvOff || final;
        if (!m_tvAppReady && now < m_tvRecoverAt)
        {
#ifdef GA_TEST
            gaTestTvDeferred();
#endif
            return;
        }
        if (m_tvRecover && !off)
        {
            GA_LOG("tv audio: start unmute (marker)");
            m_tvRecover = false;
            want = false;
        }
        if (off)
        {
            want = false;
            m_tvRecover = false;
            if (m_tvMayMuted) m_tvMuted = true;
        }
        if (want != m_tvWanted)
        {
            m_tvWanted = want;
            m_tvMarkerRetryAt = Clock::time_point();
        }
        if (want && now < m_tvMarkerRetryAt) return;
        // A failed mute may still have muted the TV: unmute even though m_tvMuted says off.
        if (want == m_tvMuted && (want || !m_tvMayMuted))
        {
            return;
        }
        if (!off && now < m_tvInitRetryAt) return;
        lock.unlock(); // never hold the consumers' lock over a system call
#ifdef GA_TEST
        gaTestTvCall(); // let tests queue both callers before the first completes
#endif
        int rc, init;
        unsigned transition = 0;
        {
            // One call at a time, each with the newest state: a late mute can never land after
            // the unmute at quit.
            std::lock_guard<std::mutex> call(m_tvCall);
            lock.lock();
            // Failed attempts restore m_tvMuted for retries, not the requested state.
            // Shutdown intent stays authoritative even if recovery failed ahead of us.
            want = m_tvOff ? false : m_tvWanted;
            const bool mayMuted = m_tvMayMuted;
            if (!want && !mayMuted) return; // another serialized caller already unmuted
            lock.unlock();
            // Never mute unless crash recovery evidence is already on disk.
            const bool marked = !want || data_tv_muted(m_tvDirectory.c_str(), 1) == 1;
            if (!marked)
            {
                const int error = errno;
                lock.lock();
                if (m_tvMuted == want) m_tvMuted = false;
                if (m_tvWanted)
                    m_tvMarkerRetryAt = Clock::now() + std::chrono::milliseconds(m_options.tvMarkerRetryMs);
                GA_LOG("tv audio: not muting: marker write failed (%d)", error);
                return; // preserve the caller's lock; no audio call or success log
            }
            if (!m_tvInitialized)
            {
                m_tvInit = sceAudioOutInit();
                m_tvInitialized = m_tvInit == 0;
                GA_LOG("tv audio: init rc=%d", m_tvInit);
                if (!m_tvInitialized)
                {
                    // No mute was attempted: discard only this attempt's new marker.
                    if (want && !mayMuted && data_tv_muted(m_tvDirectory.c_str(), 0) < 0)
                        GA_LOG("tv audio: marker removal failed");
                    lock.lock();
                    m_tvInitRetryAt = Clock::now() + std::chrono::milliseconds(m_options.tvInitRetryMs);
                    if (want)
                    {
                        if (m_tvMuted == want) m_tvMuted = !want;
#ifdef GA_TEST
                        gaTestTvInitFailed(); // cleanup complete; tests can hold retries here
#endif
                        return; // keep the transition pending, with the caller's lock held
                    }
                    lock.unlock();
                    // The mute service may accept recovery or shutdown unmute even
                    // when initialization fails. Only SetAllMute may clear the marker.
                    GA_LOG("tv audio: unmute despite init failure");
                }
            }
            rc = sceAudioOutSetAllMute(want ? 1 : 0);
            if (!want && rc == 0 && data_tv_muted(m_tvDirectory.c_str(), 0) < 0)
                GA_LOG("tv audio: marker removal failed");
            init = m_tvInit;
            lock.lock();
            if (rc == 0)
            {
                m_tvMuted = want;
                transition = ++m_tvTransition;
            }
            else {
                m_tvMuted = !want; // Leave transition pending, including uncertain failed mute.
                m_tvInitRetryAt = Clock::now() + std::chrono::milliseconds(m_options.tvInitRetryMs);
            }
            if (want) m_tvMayMuted = true; // even a failed call may have changed TV state
            if (!want && rc == 0) m_tvMayMuted = false;
            lock.unlock();
        }
        // Headset and USB state take their own locks: read the name before m_mutex.
        const std::string device = want && rc == 0 ? tvHeadsetName() : std::string();
        lock.lock();
        if (rc == 0 && transition != m_tvTransition) return;
        if (rc == 0)
            GA_LOG(want ? "tv audio: muted (headset has game audio)" : "tv audio: unmuted");
        // Every real change is shown; an unmute only after a mute we announced (the
        // forced unmute at start and quit is not news).
        if (!device.empty())
        {
            notify_tv(1, device.c_str());
            m_tvNoticed = true;
        }
        else if (!want && rc == 0 && m_tvNoticed)
        {
            notify_tv(0, nullptr);
            m_tvNoticed = false;
        }
        if (rc != 0 || init != 0)
        {
            GA_LOG("tv audio: sceAudioOut init %d, mute %d", init, rc);
        }
    }

    // m_mutex held on entry and exit. The capture is down; try again after the next backoff.
    void failed(std::unique_lock<std::mutex>& lock, [[maybe_unused]] const char* why)
    {
        if (m_state == State::Open)
        {
            m_state = State::Closing;
            lock.unlock();
            m_capture.close();
            lock.lock();
        }
        m_state = State::Closed;
        m_verifyAt = Clock::time_point();
        const int step = std::min(m_failures, 3);
        m_failures++;
        m_nextTry = Clock::now() + std::chrono::milliseconds(m_options.backoffMs[step]);
        GA_LOG("game audio: %s; opening again in %d ms", why, m_options.backoffMs[step]);
        m_closed.notify_all();
    }

    void loop()
    {
        std::vector<float> buffer(kRecordBytes / 4);
        std::unique_lock<std::mutex> lock(m_mutex);
        while (!m_quit)
        {
            tvMute(lock); // each pass: a pref change shows within the 3 ms poll while open
            if (m_holders == 0)
            {
                if (m_state == State::Open)
                {
                    m_state = State::Closing;
                    lock.unlock();
                    m_capture.close(); // the one Terminate, when the last holder let go
                    lock.lock();
                    m_state = State::Closed;
                    m_verifyAt = Clock::time_point();
                    GA_LOG("game audio: closed, nobody needs it");
                }
                m_failures = 0;
                m_nextTry = Clock::time_point();
                m_closed.notify_all();
                tvMute(lock); // nobody left: never stay muted
                const bool retryTv = m_tvMuted || m_tvMayMuted || m_tvRecover;
#ifdef GA_TEST
                gaTestTvIdleWait(retryTv);
#endif
                if (retryTv) // the delayed unmute still has to happen while nobody holds a reader
                {
                    const auto pollAt = Clock::now() + std::chrono::milliseconds(250);
                    m_wake.wait_until(lock, m_tvRecover ? std::min(pollAt, m_tvRecoverAt) : pollAt, [this] {
                        return m_quit || m_holders > 0 || (m_tvRecover && m_tvAppReady);
                    });
                    continue;
                }
                m_wake.wait(lock, [this] { return m_quit || m_holders > 0 || m_tvRecover; });
                continue;
            }
            if (m_state != State::Open)
            {
                if (Clock::now() < m_nextTry)
                {
                    if (m_tvMuted || m_tvMayMuted || m_tvRecover) // muted: keep checking the delayed unmute during the backoff
                    {
                        m_wake.wait_until(lock, std::min(m_nextTry, Clock::now() + std::chrono::milliseconds(250)));
                        continue;
                    }
                    m_wake.wait_until(lock, m_nextTry);
                    continue;
                }
                m_state = State::Opening;
                lock.unlock();
                const bool ready = m_loaded || (m_loaded = m_prepare());
                const bool ok = ready && m_capture.start();
                lock.lock();
                if (!ok)
                {
                    m_state = State::Closed;
                    const int step = std::min(m_failures, 3);
                    m_failures++;
                    m_nextTry = Clock::now() + std::chrono::milliseconds(m_options.backoffMs[step]);
                    if (m_failures == 1 || m_failures % 10 == 0)
                    {
                        GA_LOG("game audio: could not open (%d); trying again", m_failures);
                    }
                    continue;
                }
                m_state = State::Open;
                m_opens++;
                m_generation++;
                m_flowed = false;
                m_lastRecord = m_openedAt = Clock::now();
                GA_LOG("game audio: open");
                continue;
            }
            lock.unlock();
            const int n = m_capture.read(buffer.data(), kRecordBytes);
            lock.lock();
            const auto now = Clock::now();
            if (n >= 8)
            {
                fanOut(buffer.data(), static_cast<std::size_t>(n) / 8 * 2);
                m_records++;
                if (!m_flowed)
                {
                    m_failures = 0; // sound arrives: the backoff starts over only now
                }
                m_flowed = true;
                m_lastRecord = now;
                continue; // drain: more may be waiting
            }
            if (n < 0)
            {
                failed(lock, "reads failed");
                continue;
            }
            if (m_flowed && now - m_lastRecord > std::chrono::milliseconds(m_options.stallMs))
            {
                failed(lock, "no sound arrives any more");
                continue;
            }
            // Opened (Initialize, Open and Start all said yes) but not one record yet: that is as
            // broken as one that stopped. The deadline does not depend on there ever having been sound.
            if (!m_flowed && now - m_openedAt > std::chrono::milliseconds(m_options.firstMs))
            {
                failed(lock, "no sound after opening");
                continue;
            }
            if (m_verifyAt != Clock::time_point() && now >= m_verifyAt)
            {
                m_verifyAt = Clock::time_point();
                if (m_records == m_verifySeen) // whether or not sound had flowed before
                {
                    failed(lock, "no sound after a consumer left");
                    continue;
                }
            }
            m_wake.wait_for(lock, std::chrono::milliseconds(m_options.pollMs));
        }
        if (m_state == State::Open)
        {
            m_state = State::Closing;
            lock.unlock();
            m_capture.close();
            lock.lock();
            m_state = State::Closed;
            m_closed.notify_all();
        }
    }

    bluev::AvcapCapture m_capture;
    std::function<bool()> m_prepare;
    Options m_options;
    std::mutex m_mutex;
    std::condition_variable m_wake, m_closed;
    Slot m_slot[kSlots];
    int m_holders = 0, m_failures = 0;
    State m_state = State::Closed;
    bool m_tvNoticed = false; // a "TV sound muted" notification is showing its state
    bool m_tvMuted = false, m_tvOff = false, m_tvMayMuted = false, m_tvWanted = false;
    bool m_tvRecover = false, m_tvAppReady = false, m_tvInitialized = false;
    int m_tvInit = 0;
    unsigned m_tvTransition = 0;
    std::string m_tvDirectory;
    Clock::time_point m_tvRecoverAt{}, m_tvMarkerRetryAt{}, m_tvInitRetryAt{};
    Clock::time_point m_tvPlayed{}; // when a headset last played the game sound
    std::mutex m_tvCall; // serialises the mute calls (taken before m_mutex, never while holding it)
    bool m_quit = false, m_loaded = false, m_flowed = false;
    unsigned m_opens = 0, m_generation = 0;
    unsigned long m_records = 0, m_verifySeen = 0;
    Clock::time_point m_nextTry{}, m_lastRecord{}, m_verifyAt{}, m_openedAt{};
    std::thread m_thread; // last: it starts running the moment the members above exist
};

} // namespace

#ifndef GA_TEST
namespace
{
GameAudio& owner()
{
    static bluev::AvcapLibrary library;
    static GameAudio game(library, [] { return library.load(); });
    return game;
}
} // namespace

extern "C" {
int ga_acquire(void)
{
    return owner().acquire();
}
int ga_acquire_headset(void)
{
    return owner().acquire(true);
}
void ga_tv_start(const char* directory)
{
    owner().tvStart(directory);
}
void ga_tv_app_ready(void)
{
    owner().tvAppReady();
}
void ga_tv_unmute(int final)
{
    owner().tvOff(final != 0);
}
void ga_release(int id)
{
    owner().release(id);
}
int ga_read(int id, float* pcm, unsigned max_bytes)
{
    return owner().read(id, pcm, max_bytes);
}
int ga_read2(int id, float* pcm, unsigned max_bytes, unsigned stale_ms, int* discontinuity)
{
    return owner().read(id, pcm, max_bytes, stale_ms, discontinuity);
}
int ga_live(void)
{
    return owner().live() ? 1 : 0;
}
unsigned ga_queued_frames(int id, int* discontinuity)
{
    return owner().queued(id, discontinuity);
}
}
#endif
