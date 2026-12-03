// SPDX-License-Identifier: GPL-3.0-or-later
// The AVDTP/A2DP session: finds the device's SBC sink, configures it and
// opens the media channel, or follows the device when it drives the
// procedure itself.
#pragma once

#include <atomic>
#include <cstdint>

#include "core/audio/a2dp_params.hpp"
#include "core/bluetooth/bt_stack.hpp"
#include "core/ports/clock.hpp"

namespace bluev
{

class A2dpSession
{
  public:
    A2dpSession(BtStack& bt, IClock& clock);

    // Accept the signaling channel when the device opens it, even before a
    // session has started (it dials in as soon as the link is up).
    void listen();
    // Forget everything about the previous session, including a stop request.
    void reset();

    // `initiatedByUs`: we made the connection, so the device is not expected
    // to start the AVDTP procedure for long.
    // Waits for the device to open the signaling channel (or opens it), then
    // either follows the device's own setup or drives it: discover, configure,
    // open. False when the link goes or no media channel results.
    bool start(bool initiatedByUs);
    // Closes the media and signaling channels (does nothing once the link is lost).
    void stop();

    // The sound quality for the next session (kQualityNormal or kQualityHigh);
    // from any thread. A session in progress keeps the one it started with.
    void setQuality(int quality)
    {
        m_quality.store(quality);
    }

    // stop request from the service, read by the streaming loop
    void requestStop(bool stop = true)
    {
        m_stopRequested.store(stop);
    }
    bool stopRequested() const
    {
        return m_stopRequested.load();
    }

    // The result of start(): what is being streamed, and the two channels.
    const A2dpConfig& config() const
    {
        return m_config;
    }
    bool peerReleased() const { return m_peerReleased; }
    bool resumeAfterPeerClose();
    bool suspended() const { return m_suspended; }
    // Service from the streamer, never from a signaling callback. True only
    // when this call accepted a Start for the still-current suspension.
    bool resumeIfSuspended(bool audioPending);
    std::uint64_t streamGeneration() const { return m_streamGeneration; }
    L2Channel& media()
    {
        return m_media;
    }
    L2Channel& signaling()
    {
        return m_sig;
    }

  private:
    void onSignal(const std::uint8_t* buf, int len);
    int command(std::uint8_t signal, const std::uint8_t* params, int len, std::uint64_t deadline = ~std::uint64_t{0}, bool resuming = false); // the answer's type (2 = accept), or -1
    bool openSignaling(bool initiatedByUs, bool& openedByUs);
    void waitForPeerSetup(bool openedByUs);
    bool followPeer(std::uint64_t deadline); // the device configured the stream itself
    bool driveSetup(); // we configure it
    bool findSbcSink(std::uint32_t& caps, std::uint64_t tried, std::uint64_t deadline);
    bool configureSink(std::uint32_t caps, std::uint64_t deadline);
    bool sendStart(std::uint8_t seidByte, std::uint64_t deadline);

    BtStack& m_bt;
    IClock& m_clock;
    L2Channel m_sig{"signaling", 0x40};
    L2Channel m_media{"media", 0x42};
    A2dpConfig m_config;
    std::atomic<int> m_quality{0};

    std::uint8_t m_sinkSeid = 0;       // the device's SBC sink endpoint
    bool m_delayReporting = false;     // the sink offered delay reporting (category 8)

  public:
    // The sink's last reported playback delay in tenths of a millisecond, -1 when none.
    int delayReport() const
    {
        return m_delayReport.load();
    }

  private:
    std::atomic<int> m_delayReport{-1};
    std::uint8_t m_label = 0;          // transaction label of the next command
    std::uint8_t m_response[256] = {}; // the answer to the command in flight
    std::uint32_t m_responseLength = 0;
    bool m_responseReady = false;

    // the device may drive the AVDTP procedure itself when it reconnects
    bool m_suspended = false, m_peerReleased = false;
    std::uint64_t m_streamGeneration = 0;
    std::uint64_t m_suspendRevision = 0, m_resumeAt = 0;
    unsigned m_resumeAttempts = 0;
    std::uint8_t m_remoteSeid = 0; // current remote endpoint, already shifted
    bool m_setupCommandFailed = false;
    std::uint32_t m_activeCaps = 0;
    bool m_peerConfigured = false, m_peerOpened = false, m_peerStarted = false;
    std::uint32_t m_peerCaps = 0;        // the SBC setting it chose
    std::uint8_t m_peerSeid = 0;         // the endpoint it configured, as the byte it sent (seid << 2)
    std::uint64_t m_peerLastCommand = 0; // when its last command arrived, in clock ms

    std::atomic<bool> m_stopRequested{false};
};

} // namespace bluev
