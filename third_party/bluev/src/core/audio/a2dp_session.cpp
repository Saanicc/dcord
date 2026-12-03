// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/audio/a2dp_session.hpp"

#include <algorithm>
#include <cstring>
#include <vector>

#include "core/audio/avdtp.hpp"
#include "core/hex.hpp"
#include "core/ports/log.hpp"

namespace bluev
{

namespace
{
constexpr std::uint16_t kAvdtpPsm = 0x19;

// the media channel carries no frames we need
void ignoreMedia(std::uint32_t, const std::uint8_t*, int)
{
}
} // namespace

A2dpSession::A2dpSession(BtStack& bt, IClock& clock) : m_bt(bt), m_clock(clock)
{
}

void A2dpSession::listen()
{
    m_bt.bindInbound(kAvdtpPsm, m_sig, [this](std::uint32_t, const std::uint8_t* buf, int len) { onSignal(buf, len); });
}

void A2dpSession::reset()
{
    m_suspended = m_peerReleased = false;
    m_streamGeneration = 0;
    m_suspendRevision = m_resumeAt = 0;
    m_resumeAttempts = 0;
    m_remoteSeid = 0;
    m_setupCommandFailed = false;
    m_activeCaps = 0;
    m_delayReporting = false;
    m_delayReport.store(-1);
    m_sinkSeid = 0;
    m_sig.reset();
    m_media.reset();
    m_peerConfigured = false;
    m_peerOpened = false;
    m_peerStarted = false;
    m_peerCaps = 0;
    m_peerSeid = 0;
    m_peerLastCommand = 0;
    m_responseReady = false;
    m_stopRequested.store(false);
}

// send one AVDTP signaling command and wait for its answer; the type of the
// answer (2 = accept) or -1
int A2dpSession::command(std::uint8_t signal, const std::uint8_t* params, int len, std::uint64_t deadline, bool resuming)
{
    std::uint8_t cmd[2 + 62];
    const auto generation = m_streamGeneration;
    const auto suspension = m_suspendRevision;
    for (int attempt = 0; attempt < (resuming ? 1 : 2) && !m_bt.cancelled(); attempt++)
    {
        if (resuming && (stopRequested() || m_bt.linkLost())) break;
        if (m_clock.nowMs() >= deadline) break;
        m_label = (m_label + 1) & 0xf;
        const std::size_t n = avdtp::buildCommand(m_label, signal, params, len, cmd);
        m_responseReady = false;
        logLine("avdtp: > command %#04x label %d: %s", signal, m_label, hexStart(cmd, static_cast<int>(n)).c_str());
        if (!m_bt.send(m_sig.theirCid, cmd, static_cast<int>(n))) break;
        const auto now = m_clock.nowMs();
        if (now >= deadline) break;
        const auto left = static_cast<std::uint32_t>(std::min<std::uint64_t>(8000, deadline - now));
        if (m_bt.wait([this, generation, signal, suspension, resuming] { return m_responseReady || m_streamGeneration != generation ||
                (resuming && (m_suspendRevision != suspension || m_media.closed || m_sig.closed)) ||
                (signal == avdtp::kStart && stopRequested()); }, left))
        {
            if (resuming && (m_suspendRevision != suspension || m_media.closed || m_sig.closed ||
                    m_bt.cancelled() || m_bt.linkLost())) break;
            if (m_streamGeneration != generation || (signal == avdtp::kStart && stopRequested())) break;
            return m_response[0] & 3;
        }
        if (m_bt.linkLost()) break;
    }
    if (!resuming) m_setupCommandFailed = true;
    logLine("avdtp: signal %#04x unanswered or superseded", signal);
    return -1;
}

bool A2dpSession::resumeIfSuspended(bool audioPending)
{
    if (!m_suspended || !audioPending || m_peerReleased || !m_peerConfigured ||
        m_media.closed || m_sig.closed || !m_media.up || !m_media.configured ||
        !m_remoteSeid || stopRequested() || m_bt.cancelled() || m_bt.linkLost() ||
        m_resumeAttempts >= 4 || m_clock.nowMs() < m_resumeAt) return false;
    const auto generation = m_streamGeneration;
    const auto suspension = m_suspendRevision;
    const unsigned attempt = ++m_resumeAttempts;
    const int status = command(avdtp::kStart, &m_remoteSeid, 1, m_clock.nowMs() + 1000, true);
    if (m_streamGeneration != generation || m_suspendRevision != suspension ||
        m_peerReleased || m_media.closed || m_sig.closed || stopRequested() ||
        m_bt.cancelled() || m_bt.linkLost()) return false;
    if (status == avdtp::kAccept && m_responseLength >= 2 && m_response[1] == avdtp::kStart)
    {
        m_suspended = false;
        m_peerStarted = true;
        logLine("avdtp: source resumed after Suspend (attempt %u)", attempt);
        return true;
    }
    // One Start per service call; failed attempts back off 1, 2, then 4 s.
    m_resumeAt = m_clock.nowMs() + (1000u << std::min(attempt - 1, 2u));
    if (attempt == 4) logLine("avdtp: resume exhausted 4 attempts; keeping stream suspended");
    return false;
}

void A2dpSession::stop()
{
    const std::uint8_t sep = static_cast<std::uint8_t>(m_sinkSeid << 2);

    if (m_bt.linkLost())
    {
        return;
    }
    if (m_media.theirCid != 0 && !m_media.closed)
    {
        command(avdtp::kClose, &sep, 1);
        m_bt.closeChannel(m_media);
    }
    m_bt.closeChannel(m_sig);
}

// Gets the AVDTP signaling channel up, from either side. `openedByUs` tells
// which side did it. False when neither did.
bool A2dpSession::openSignaling(bool initiatedByUs, bool& openedByUs)
{
    const auto onFrame = [this](std::uint32_t, const std::uint8_t* buf, int len) { onSignal(buf, len); };
    const auto signalingUp = [this] { return m_sig.up && m_sig.configured; };

    openedByUs = false;

    // Many headsets open the AVDTP signaling channel themselves when they
    // reconnect; give them a moment before opening it ourselves. When we made
    // the connection the wait is short: some headsets hang up if the host has
    // not started anything (the Sony WH-CH720N after about eight seconds, the
    // WH-1000XM5 after two to three), while others (the Creative speaker)
    // only open the channel after that. If our own attempt fails the headset
    // still gets the rest of the twenty seconds.
    m_bt.bindInbound(kAvdtpPsm, m_sig, onFrame);
    m_bt.wait(signalingUp, initiatedByUs ? 1000 : 20000);
    if (m_sig.connDone && signalingUp())
    {
        logLine("avdtp: the device opened the signaling channel");
        return true;
    }
    if (m_bt.openChannel(m_sig, kAvdtpPsm, onFrame))
    {
        openedByUs = true;
        logLine("avdtp: signaling channel opened by us");
        return true;
    }
    if (!initiatedByUs || m_bt.linkLost())
    {
        return false;
    }
    m_bt.wait(signalingUp, 17000);
    if (!(m_sig.connDone && signalingUp()))
    {
        return false;
    }
    logLine("avdtp: the device opened the signaling channel");
    return true;
}

// Give the headset time to run the procedure itself. As long as it keeps
// sending commands it is driving, however slowly (the pause between its
// commands has been seen to reach two seconds); only a headset that has been
// silent for four seconds is left to us, and never wait longer than twenty
// seconds in all.
void A2dpSession::waitForPeerSetup(bool openedByUs)
{
    const std::uint64_t began = m_clock.nowMs();

    while (!m_bt.cancelled() && !m_bt.linkLost() && !m_peerConfigured)
    {
        const std::uint64_t now = m_clock.nowMs();
        const std::uint64_t quietSince = m_peerLastCommand > began ? m_peerLastCommand : began;

        if (now - quietSince >= (openedByUs ? 1500u : 4000u) || now - began >= 20000)
        {
            break;
        }
        m_bt.poll(50);
    }
}

bool A2dpSession::start(bool initiatedByUs)
{
    bool openedByUs = false;

    if (!openSignaling(initiatedByUs, openedByUs))
    {
        return false;
    }
    waitForPeerSetup(openedByUs);
    if (m_bt.cancelled()) return false;
    const auto deadline = m_clock.nowMs() + 20000;
    for (unsigned attempt = 0; attempt < 3 && m_clock.nowMs() < deadline; ++attempt)
    {
        if (m_bt.cancelled() || m_bt.linkLost() || stopRequested()) return false;
        const auto generation = m_streamGeneration;
        if (m_peerConfigured) m_peerReleased = false;
        else if (m_peerReleased) return false; // caller has not installed its session tick yet
        if (m_peerConfigured ? followPeer(deadline) : driveSetup()) return true;
        if (m_streamGeneration == generation || !m_peerConfigured) return false;
        // An accepted peer configuration superseded our setup: follow it boundedly.
    }
    return false;
}

// Resume is called only from Radio's active session loop, with tick handling up.
bool A2dpSession::resumeAfterPeerClose()
{
    const auto deadline = m_clock.nowMs() + 20000;
    for (unsigned attempt = 0; attempt < 3 && m_clock.nowMs() < deadline; ++attempt)
    {
        while (m_peerReleased && !m_peerConfigured && !m_bt.cancelled() &&
               !m_bt.linkLost() && !stopRequested())
        {
            const auto now = m_clock.nowMs();
            if (now >= deadline) break;
            if (!m_bt.poll(static_cast<std::uint32_t>(std::min<std::uint64_t>(50, deadline - now)))) return false;
        }
        if (!m_peerConfigured || m_bt.cancelled() || m_bt.linkLost() || stopRequested() ||
            m_clock.nowMs() >= deadline) return false;
        const auto generation = m_streamGeneration;
        m_peerReleased = false;
        if (followPeer(deadline)) return true;
        if (!m_peerReleased && (m_streamGeneration == generation || !m_peerConfigured)) return false;
    }
    return false;
}

// the device configured the stream itself
bool A2dpSession::followPeer(std::uint64_t deadline)
{
    const auto generation = m_streamGeneration;
    const auto released = [this, generation] {
        return m_streamGeneration != generation || m_peerReleased || !m_peerConfigured || m_media.closed ||
            m_bt.cancelled() || m_bt.linkLost() || stopRequested();
    };
    const auto budget = [this, deadline](std::uint64_t wanted) {
        const auto now = m_clock.nowMs();
        return static_cast<std::uint32_t>(now < deadline ? std::min(wanted, deadline - now) : 0);
    };
    if (released() || m_clock.nowMs() >= deadline) return false;
    logLine("avdtp: the device configured the stream itself (%02x %02x, bitpool %u-%u)", m_peerCaps & 0xff,
            m_peerCaps >> 8 & 0xff, m_peerCaps >> 16 & 0xff, m_peerCaps >> 24);
    if (!chooseA2dpParams(m_peerCaps, m_quality.load(), m_config))
    {
        return false;
    }

    // it opens the media channel towards us; wait for that, and for its Start
    m_bt.wait([this, &released] { return m_peerOpened || released(); }, budget(6000));
    if (released()) return false;
    m_bt.bindInbound(kAvdtpPsm, m_media, ignoreMedia);
    m_bt.wait([this, &released] { return (m_media.up && m_media.configured) || released(); }, budget(6000));
    if (released() || !(m_media.up && m_media.configured))
    {
        logLine("avdtp: the media channel did not open");
        return false;
    }
    m_bt.wait([this, &released] { return m_peerStarted || released(); }, budget(300));
    if (released() || m_clock.nowMs() >= deadline) return false;
    if (!m_peerStarted)
    {
        const bool started = sendStart(m_peerSeid, deadline);
        if (released()) return false;
        m_peerStarted = started && !m_suspended;
    }
    logLine("avdtp: streaming SBC %d Hz, bitpool %d (the device drove it, started=%d)", m_config.rate, m_config.bitpool,
            m_peerStarted);
    return !released(); // like driveSetup: a device that ignores Start is streamed to anyway
}

// Sends Start for the endpoint `seidByte` (seid << 2). A device that refuses is
// streamed to anyway.
bool A2dpSession::sendStart(std::uint8_t seidByte, std::uint64_t deadline)
{
    const int status = command(avdtp::kStart, &seidByte, 1, deadline);

    if (status != 2)
    {
        logLine("avdtp: start status %d, streaming anyway", status);
    }
    return status == 2;
}

// Asks the device what it has and picks its first SBC sink (m_sinkSeid, and the
// SBC capabilities in `caps`).
bool A2dpSession::findSbcSink(std::uint32_t& caps, std::uint64_t tried, std::uint64_t deadline)
{
    avdtp::Endpoint endpoints[15];

    if (command(avdtp::kDiscover, nullptr, 0, deadline) != 2)
    {
        logLine("avdtp: discover failed");
        return false;
    }
    const int count = avdtp::parseEndpoints(m_response, static_cast<int>(m_responseLength), endpoints, 15);

    for (int i = 0; i < count && m_clock.nowMs() < deadline; i++)
    {
        const std::uint8_t seidByte = static_cast<std::uint8_t>(endpoints[i].seid << 2);

        if (!endpoints[i].isSink || (tried & (std::uint64_t{1} << endpoints[i].seid))) // source, not a sink
        {
            continue;
        }
        // Get All Capabilities (AVDTP 1.3) also lists delay reporting, which Get
        // Capabilities leaves out; a headset older than 1.3 refuses it and gets the old one
        const auto sbcFrom = [&](std::uint8_t signal) {
            return !m_setupCommandFailed && m_clock.nowMs() < deadline && command(signal, &seidByte, 1, deadline) == 2 && static_cast<int>(m_responseLength) >= 4 &&
                   avdtp::findSbcCapabilities(m_response, static_cast<int>(m_responseLength), caps);
        };
        if (!sbcFrom(avdtp::kGetAllCapabilities) && !sbcFrom(avdtp::kGetCapabilities))
        {
            if (m_setupCommandFailed) return false;
            continue;
        }
        m_delayReporting = false;
        for (std::uint32_t at = 2; at + 1 < m_responseLength; at += 2u + m_response[at + 1])
        {
            m_delayReporting = m_delayReporting || m_response[at] == 0x08;
        }
        m_sinkSeid = endpoints[i].seid;
        return true;
    }
    logLine("avdtp: the device has no SBC sink");
    return false;
}

// Try only encoder-supported choices, intersected with the peer's capabilities.
// At most 8 distinct configurations per endpoint and 20 seconds in total: a refusing
// headset must not leave the user waiting minutes.
bool A2dpSession::configureSink(std::uint32_t caps, std::uint64_t deadline)
{
    std::vector<A2dpConfig> choices;
    const auto add = [&](std::uint32_t subset, bool minimum) {
        A2dpConfig c;
        if (!chooseA2dpParams(subset, m_quality.load(), c)) return;
        if (minimum) c.bitpool = c.poolMin;
        for (const auto& old : choices)
            if (old.freqMode == c.freqMode && old.cfg == c.cfg && old.bitpool == c.bitpool) return;
        if (choices.size() < 8) choices.push_back(c);
    };
    std::vector<std::uint32_t> preferred;
    preferred.push_back(caps);
    if (caps & 0x20) preferred.push_back((caps & ~0xf0u) | 0x20);
    if (caps & 2) preferred.push_back((caps & ~0x0fu) | 2);
    if ((caps & 0x22) == 0x22) preferred.push_back((caps & ~0xffu) | 0x22);
    for (auto subset : preferred) add(subset, false);
    for (auto subset : preferred) add(subset, true);
    for (unsigned frequency : {0x10u, 0x20u})
    for (unsigned mode : {1u, 2u})
    for (unsigned blocks : {0x10u, 0x20u, 0x40u, 0x80u})
    for (unsigned bands : {4u, 8u})
    for (unsigned allocation : {1u, 2u})
    {
        const unsigned first = frequency | mode, second = blocks | bands | allocation;
        if ((caps & first) != first || ((caps >> 8) & second) != second) continue;
        const auto subset = (caps & 0xffff0000u) | (second << 8) | first;
        add(subset, false); add(subset, true);
    }
    bool delay = m_delayReporting;
    const auto generation = m_streamGeneration;
    for (const auto& c : choices)
    {
        if (m_bt.cancelled() || m_bt.linkLost() || m_clock.nowMs() >= deadline) return false;
        const std::uint8_t cfg[] = {static_cast<std::uint8_t>(m_sinkSeid << 2), 4, 1, 0,
            7, 6, 0, 0, c.freqMode, c.cfg, static_cast<std::uint8_t>(c.bitpool),
            static_cast<std::uint8_t>(c.bitpool), 8, 0};
        int status = command(avdtp::kSetConfiguration, cfg, delay ? 14 : 12, deadline);
        if (status == 3 && delay)
        {
            delay = false; // Retry the identical codec once without the optional category.
            status = command(avdtp::kSetConfiguration, cfg, 12, deadline);
        }
        if (m_streamGeneration != generation || m_peerReleased) return false;
        if (status == 2)
        {
            m_config = c;
            m_delayReporting = delay;
            m_activeCaps = c.freqMode | (static_cast<std::uint32_t>(c.cfg) << 8) |
                (static_cast<std::uint32_t>(c.bitpool) << 16) | (static_cast<std::uint32_t>(c.bitpool) << 24);
            m_peerConfigured = true;
            m_remoteSeid = static_cast<std::uint8_t>(m_sinkSeid << 2);
            return true;
        }
        if (status < 0) return false;
    }
    return false;
}

// we configure the stream: exhaust supported SBC choices before another endpoint
bool A2dpSession::driveSetup()
{
    std::uint64_t tried = 0;
    m_setupCommandFailed = false;
    m_peerReleased = m_suspended = false;
    const auto generation = m_streamGeneration;
    const auto released = [this, generation] {
        return m_streamGeneration != generation || m_peerReleased || !m_peerConfigured || m_media.closed;
    };
    const auto deadline = m_clock.nowMs() + 20000;
    bool configured = false;
    m_delayReport.store(-1);
    for (unsigned endpoint = 0; endpoint < 15 && m_clock.nowMs() < deadline; ++endpoint)
    {
        std::uint32_t caps = 0;
        if (!findSbcSink(caps, tried, deadline)) break;
        tried |= std::uint64_t{1} << m_sinkSeid;
        if (configureSink(caps, deadline)) { configured = true; break; }
        if (m_setupCommandFailed || m_peerReleased || m_bt.cancelled() || m_bt.linkLost()) break;
    }
    if (!configured) return false;
    const std::uint8_t sink = static_cast<std::uint8_t>(m_sinkSeid << 2);
    if (command(avdtp::kOpen, &sink, 1, deadline) != 2)
    {
        logLine("avdtp: open refused");
        return false;
    }

    if (m_streamGeneration != generation || m_peerReleased || !m_peerConfigured) return false;
    // The old media channel may have been retired before this outgoing setup.
    if (m_media.closed) m_media.reset();
    // the headset opens the media channel towards us; open it ourselves when it does not
    m_bt.bindInbound(kAvdtpPsm, m_media, ignoreMedia);
    const auto budget = [this, deadline](std::uint64_t wanted) {
        const auto now = m_clock.nowMs();
        return static_cast<std::uint32_t>(now < deadline ? std::min(wanted, deadline - now) : 0);
    };
    m_bt.wait([this, &released] { return (m_media.up && m_media.configured) || released(); }, budget(1500));
    if (released()) return false;
    if (!(m_media.connDone && m_media.up && m_media.configured) && !m_bt.openChannel(m_media, kAvdtpPsm, ignoreMedia, deadline))
    {
        return false;
    }
    m_bt.wait(released, budget(300)); // let the channel settle, but stop on a new release
    if (released() || m_clock.nowMs() >= deadline) return false;
    const bool started = command(avdtp::kStart, &sink, 1, deadline) == 2;
    if (released()) return false;
    m_peerOpened = true;
    m_peerStarted = started && !m_suspended;
    logLine("avdtp: streaming SBC %d Hz, bitpool %d", m_config.rate, m_config.bitpool);
    return true;
}

void A2dpSession::onSignal(const std::uint8_t* buf, int len)
{
    avdtp::Header h;
    avdtp::PeerConfig peer;
    std::uint8_t rsp[16];
    std::size_t n;

    if (!avdtp::parseHeader(buf, len, h))
    {
        logLine("avdtp: < unreadable, %d bytes: %s", len, hexStart(buf, len).c_str());
        return;
    }
    logLine("avdtp: < %s %#04x label %d: %s", h.type == avdtp::kCommand ? "command" : "answer", h.signal, h.label,
            hexStart(buf, len).c_str());
    if (h.type != avdtp::kCommand)
    {
        if (h.label == m_label)
        { // the answer to our pending transaction
            m_responseLength = len < 256 ? static_cast<std::uint32_t>(len) : 256;
            std::memcpy(m_response, buf, m_responseLength);
            m_responseReady = true;
        }
        return;
    }

    m_peerLastCommand = m_clock.nowMs(); // the headset is driving
    const bool singleEndpoint = h.signal == avdtp::kGetConfiguration || h.signal == avdtp::kOpen ||
        h.signal == avdtp::kStart || h.signal == avdtp::kSuspend || h.signal == avdtp::kClose || h.signal == avdtp::kAbort;
    if (singleEndpoint && len < 3)
    {
        n = avdtp::buildReject(h.label, h.signal, 0x11, rsp); // BAD_LENGTH
    }
    else if (h.signal == avdtp::kDiscover)
    {
        n = avdtp::buildDiscoverAccept(h.label, rsp);
    }
    else if (h.signal == avdtp::kGetCapabilities || h.signal == avdtp::kGetAllCapabilities)
    {
        n = avdtp::buildCapabilitiesAccept(h.label, h.signal, rsp);
    }
    else if (h.signal == avdtp::kSetConfiguration && avdtp::parseSetConfiguration(buf, len, peer))
    {
        ++m_streamGeneration;
        m_suspended = false; // a fresh stream must not inherit Close/Abort's suspension
        m_peerSeid = peer.seid;
        m_remoteSeid = peer.seid;
        if (m_media.closed) m_media.reset();
        m_delayReporting = false;
        for (int at = 4; at + 2 <= len; )
        {
            const int size = buf[at + 1];
            if (size > len - at - 2) break;
            if (buf[at] == 8) m_delayReporting = true;
            at += 2 + size;
        }
        if (peer.haveSbc)
        {
            m_activeCaps = m_peerCaps = peer.caps;
            m_peerConfigured = true;
        }
        n = avdtp::buildAccept(h.label, avdtp::kSetConfiguration, rsp);
    }
    else if (h.signal == avdtp::kDelayReport && len >= 5)
    {
        // acceptor seid, then the delay in tenths of a millisecond (big endian)
        m_delayReport.store((buf[3] << 8) | buf[4]);
        logLine("avdtp: the headset reports a playback delay of %.1f ms", m_delayReport.load() / 10.0);
        n = avdtp::buildAccept(h.label, h.signal, rsp);
    }
    else if (h.signal == avdtp::kOpen || h.signal == avdtp::kStart)
    {
        (h.signal == avdtp::kOpen ? m_peerOpened : m_peerStarted) = true;
        if (h.signal == avdtp::kStart) m_suspended = false;
        else m_bt.bindInbound(kAvdtpPsm, m_media, ignoreMedia);
        n = avdtp::buildAccept(h.label, h.signal, rsp);
    }
    else if (h.signal == avdtp::kSuspend && len >= 3)
    {
        m_peerStarted = false;
        m_suspended = true;
        ++m_suspendRevision;
        m_resumeAttempts = 0;
        m_resumeAt = 0;
        n = avdtp::buildAccept(h.label, h.signal, rsp);
    }
    else if ((h.signal == avdtp::kClose || h.signal == avdtp::kAbort) && len >= 3)
    {
        ++m_streamGeneration;
        m_peerReleased = true;
        m_peerStarted = m_peerOpened = m_peerConfigured = false;
        m_peerCaps = m_activeCaps = 0;
        m_suspended = true;
        // A signalling callback must not wait for a disconnection response.
        // Retire only media; signalling and unrelated profiles remain usable.
        m_bt.retireChannel(m_media);
        m_delayReporting = false;
        m_delayReport.store(-1);
        n = avdtp::buildAccept(h.label, h.signal, rsp);
    }
    else if (h.signal == avdtp::kGetConfiguration && len >= 3)
    {
        if (!m_peerConfigured) n = avdtp::buildReject(h.label, h.signal, 0x31, rsp); // BAD_STATE
        else
        {
            n = avdtp::buildAccept(h.label, h.signal, rsp);
            const std::uint8_t config[] = {1, 0, 7, 6, 0, 0,
                static_cast<std::uint8_t>(m_activeCaps), static_cast<std::uint8_t>(m_activeCaps >> 8),
                static_cast<std::uint8_t>(m_activeCaps >> 16), static_cast<std::uint8_t>(m_activeCaps >> 24)};
            std::memcpy(rsp + n, config, sizeof config); n += sizeof config;
            if (m_delayReporting) { rsp[n++] = 8; rsp[n++] = 0; }
        }
    }
    else if (h.signal == avdtp::kReconfigure)
    {
        n = avdtp::buildReject(h.label, h.signal, len >= 5 ? 0x29 : 0x11, rsp); // UNSUPPORTED_CONFIGURATION / BAD_LENGTH
        rsp[3] = rsp[2]; rsp[2] = len >= 4 ? buf[3] : 0; n = 4; // category, error
    }
    else if (h.signal == avdtp::kSecurityControl)
    {
        n = avdtp::buildReject(h.label, h.signal, len >= 3 ? 0x27 : 0x11, rsp); // BAD_CP_FORMAT / BAD_LENGTH
    }
    else
    { // anything else: general reject
        n = avdtp::buildReject(h.label, h.signal, 0x19, rsp);
    }
    logLine("avdtp: > %s %#04x label %d", (rsp[0] & 3) == avdtp::kAccept ? "accept" : "reject", h.signal, h.label);
    m_bt.send(m_sig.theirCid, rsp, static_cast<int>(n));
}

} // namespace bluev
