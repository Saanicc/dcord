// SPDX-License-Identifier: GPL-3.0-or-later
// L2CAP channels and the signaling command handler
#include <algorithm>
#include <cstring>

#include "core/bluetooth/bt_stack.hpp"
#include "core/bytes.hpp"
#include "core/ports/log.hpp"

namespace bluev
{

namespace
{

// The least a signaling command of this code carries after its 4 byte header:
// connection request 4, connection response 8, configure request 4, configure
// response 6, disconnection request and response 4, information request 2.
// Other codes are not read.
std::uint16_t minimumLength(std::uint8_t code)
{
    switch (code)
    {
    case 0x02:
        return 4;
    case 0x03:
        return 8;
    case 0x04:
        return 4;
    case 0x05:
        return 6;
    case 0x06:
        return 4;
    case 0x07:
        return 4;
    case 0x0a:
        return 2;
    }
    return 0;
}

} // namespace

// Channels that get frames: a new one is added once, the SDP channel never
// (it is served by the stack itself). At most kMaxChannels.
void BtStack::addChannel(L2Channel& ch, FrameHandler handler)
{
    if (m_channelCount < kMaxChannels && ch.ourCid != 0x50)
    {
        for (int i = 0; i < m_channelCount; i++)
        {
            if (m_channels[i]->ourCid == ch.ourCid)
            {
                return;
            }
        }
        m_channels[m_channelCount] = &ch;
        m_handlers[m_channelCount] = std::move(handler);
        m_channelCount++;
    }
}

L2Channel* BtStack::channelByTheirs(std::uint16_t cid)
{
    if (cid == 0x50)
    {
        return &m_sdp;
    }
    for (int i = 0; i < m_channelCount; i++)
    {
        if (m_channels[i]->ourCid == cid)
        {
            return m_channels[i];
        }
    }
    return nullptr;
}

bool BtStack::sendSignal(std::uint8_t code, std::uint8_t id, std::initializer_list<unsigned> fields)
{
    std::uint8_t pkt[4 + 2 * 4];
    std::uint8_t* p = pkt + 4;

    if (fields.size() > 4)
    {
        return false;
    }
    pkt[0] = code;
    pkt[1] = id;
    putLe16(pkt + 2, static_cast<unsigned>(2 * fields.size()));
    for (const unsigned field : fields)
    {
        putLe16(p, field);
        p += 2;
    }
    return send(1, pkt, static_cast<int>(p - pkt));
}

// Asks for the channel until the device answers; a busy device is asked again
// shortly.
BtStack::Request BtStack::requestChannel(L2Channel& ch, std::uint16_t psm, std::uint64_t deadline)
{
    int retries = 0;

    for (;;)
    {
        if (cancelled() || m_clock.nowMs() >= deadline) return Request::Failed;
        ch.connDone = false;
        if (!sendSignal(0x02, m_sigId++, {psm, ch.ourCid})) // connection request
        {
            return Request::Failed;
        }
        const auto now = m_clock.nowMs();
        if (now >= deadline || !wait([&ch] { return ch.connDone; },
            static_cast<std::uint32_t>(std::min<std::uint64_t>(10000, deadline - now))))
        {
            logLine("l2cap: %s connection timed out", ch.name);
            return Request::Failed;
        }
        if (ch.result != 4 || retries++ >= 6)
        {
            break;
        }
        // "no resources": the peer is still busy, ask again shortly
        logLine("l2cap: %s: peer busy, asking again", ch.name);
        const auto retryAt = m_clock.nowMs();
        if (retryAt >= deadline) return Request::Failed;
        poll(static_cast<std::uint32_t>(std::min<std::uint64_t>(2000, deadline - retryAt)));
        if (ch.up && ch.configured)
        {
            return Request::OpenedByPeer;
        }
    }
    if (ch.result != 0)
    {
        logLine("l2cap: %s connection refused (%d)", ch.name, static_cast<int>(ch.result));
        return Request::Failed;
    }
    return Request::Accepted;
}

bool BtStack::sendConfiguration(L2Channel& ch)
{
    if (ch.configAttempts >= 6) return false;
    const bool sent = ch.omitMtu ? sendSignal(0x04, m_sigId++, {ch.theirCid, 0}) :
        sendSignal(0x04, m_sigId++, {ch.theirCid, 0, 0x0201, ch.receiveMtu});
    if (sent) { ++ch.configAttempts; ch.configRetry = false; }
    return sent;
}

// Keeps sending configure requests until the channel is up and the device has
// configured its side too.
bool BtStack::configureChannel(L2Channel& ch, std::uint64_t outerDeadline)
{
    std::uint64_t cfgDeadline = 0;
    const std::uint64_t deadline = std::min(outerDeadline, m_clock.nowMs() + 14000);
    std::uint64_t upSince = 0;

    for (;;)
    {
        if (cancelled()) return false;
        if (ch.up && ch.configured)
        {
            return true;
        }
        // some headsets never send their own configure request; go on anyway
        // after a grace period
        if (ch.up)
        {
            if (upSince == 0)
            {
                upSince = m_clock.nowMs();
            }
            else if (m_clock.nowMs() - upSince >= 8000)
            {
                logLine("l2cap: %s: no configure request from the peer, continuing anyway", ch.name);
                return true;
            }
        }
        if (m_clock.nowMs() >= deadline || m_disconnected)
        {
            logLine("l2cap: %s configuration did not finish", ch.name);
            return false;
        }
        if (!ch.up && (ch.configRetry || (!ch.configPending && m_clock.nowMs() >= cfgDeadline)))
        {
            // configure request: our channel, no flags, option MTU (type 1, length 2)
            if (!sendConfiguration(ch))
            {
                return false;
            }
            cfgDeadline = m_clock.nowMs() + 6000;
        }
        const auto now = m_clock.nowMs();
        if (now >= deadline) return false;
        poll(static_cast<std::uint32_t>(std::min<std::uint64_t>(100, deadline - now)));
    }
}

bool BtStack::openChannel(L2Channel& ch, std::uint16_t psm, FrameHandler handler, std::uint64_t deadline)
{
    if (psm != 1 && (!linkUp() || !m_encOn))
    {
        ch.result = 3; // connection refused: security block
        return false;
    }
    if (m_clock.nowMs() >= deadline) return false;
    // Accepted inbound channels may still be finishing configuration. Preserve
    // their CID and progress; reset only an unbound or retired attempt.
    if (ch.theirCid == 0 || ch.closed) ch.reset();
    ch.psm = psm;
    addChannel(ch, std::move(handler));
    if (ch.connDone && ch.theirCid != 0) return configureChannel(ch, deadline);

    switch (requestChannel(ch, psm, deadline))
    {
    case Request::Accepted:
        return configureChannel(ch, deadline);
    case Request::OpenedByPeer:
        return true;
    case Request::Failed:
        break;
    }
    return false;
}

void BtStack::retireChannel(L2Channel& ch)
{
    m_outgoing.erase(std::remove_if(m_outgoing.begin(), m_outgoing.end(),
        [&ch](const Outgoing& frame) { return frame.cid == ch.theirCid; }), m_outgoing.end());
    if (ch.theirCid && !ch.closed && !m_disconnected)
        sendSignal(0x06, m_sigId++, {ch.theirCid, ch.ourCid});
    ch.closed = true;
    ch.up = ch.configured = false;
    ch.configRetry = ch.configPending = false;
    if (ch.onClosed) ch.onClosed();
}

void BtStack::closeChannel(L2Channel& ch)
{
    if (ch.theirCid == 0 || ch.closed || m_disconnected)
    {
        return;
    }

    m_outgoing.erase(std::remove_if(m_outgoing.begin(), m_outgoing.end(),
                                   [&ch](const Outgoing& frame) { return frame.cid == ch.theirCid; }),
                     m_outgoing.end());
    sendSignal(0x06, m_sigId++, {ch.theirCid, ch.ourCid}); // disconnection request

    wait([&ch] { return ch.closed; }, 2000);
}

void BtStack::bindInbound(std::uint16_t psm, L2Channel& ch, FrameHandler handler)
{
    // the slot of this PSM, else a free one
    Inbound* slot = nullptr;

    for (Inbound& in : m_inbound)
    {
        if (in.psm == psm)
        {
            slot = &in;
        }
    }
    for (Inbound& in : m_inbound)
    {
        if (slot == nullptr && in.psm == 0)
        {
            slot = &in;
        }
    }
    if (slot == nullptr)
    {
        slot = &m_inbound[2];
    }
    ch.psm = psm;
    slot->psm = psm;
    slot->channel = &ch;
    slot->handler = std::move(handler);
}

// The device wants a channel to one of our PSMs: SDP is always accepted, the
// PSM bound with bindInbound() when it matches, anything else is refused.
void BtStack::onChannelRequest(std::uint8_t id, const std::uint8_t* d)
{
    const std::uint16_t psm = getLe16(d);
    const std::uint16_t scid = getLe16(d + 2);
    bool sdpIn = false;
    Inbound* bound = nullptr;

    for (Inbound& in : m_inbound)
    {
        if (in.channel != nullptr && in.psm == psm)
        {
            bound = &in;
        }
    }

    if (psm != 1 && (!linkUp() || !m_encOn))
    {
        // Headsets can ask while encryptLink() is still pairing. Keep only
        // connection metadata, never dispatch a profile frame before encryption.
        if (bound != nullptr && linkUp() && m_encStatus == 0 && (!m_authDone || m_authStatus == 0))
        {
            for (auto& pending : m_pendingChannels)
            {
                if (pending.psm == psm)
                {
                    pending.id = id;
                    pending.scid = scid;
                    sendSignal(0x03, id, {bound->channel->ourCid, scid, 1, 1}); // pending: authentication pending
                    return;
                }
            }
            for (auto& pending : m_pendingChannels)
            {
                if (pending.psm == 0)
                {
                    pending = {id, psm, scid, m_clock.nowMs() + 60000};
                    sendSignal(0x03, id, {bound->channel->ourCid, scid, 1, 1});
                    return;
                }
            }
        }
        sendSignal(0x03, id, {0, scid, 3, 0}); // connection refused: security block
        return;
    }

    if (bound != nullptr && bound->channel->theirCid != 0 && !bound->channel->closed)
    {
        if (bound->channel->theirCid != scid) sendSignal(0x03, id, {0, scid, 4, 0});
        else sendSignal(0x03, id, {bound->channel->ourCid, scid, 0, 0});
        return;
    }
    if (psm != 1 && bound == nullptr)
    {
        if (m_rejectedGen != m_connGen)
        {
            m_rejectedGen = m_connGen;
            m_rejectedCount = 0;
        }
        if (m_rejectedCount++ < 2) logLine("l2cap: rejected psm %#x", psm);
        sendSignal(0x03, id, {0, scid, 2, 0});
        return;
    }
    // Keep admission pending until both Success and Configure can be queued.
    if (m_outgoing.size() > 62)
    {
        for (auto& pending : m_pendingChannels)
        {
            if (pending.psm == psm || pending.psm == 0)
            {
                pending = {id, psm, scid, m_clock.nowMs() + 60000};
                return;
            }
        }
        return;
    }
    const std::uint16_t local = psm == 1 ? 0x50 : static_cast<std::uint16_t>(bound->channel->ourCid);
    std::uint8_t success[12] = {3, id, 8, 0};
    putLe16(success + 4, local);
    putLe16(success + 6, scid);
    std::uint8_t config[8] = {4, m_sigId++, 4, 0};
    putLe16(config + 4, scid);
    if (!queueSend(1, success, sizeof success) || !queueSend(1, config, sizeof config)) return;
    for (auto& pending : m_pendingChannels)
        if (pending.psm == psm) pending = {};
    if (psm == 0x0001)
    {
        m_sdp.psm = 1;
        m_sdp.accept(scid);
        sdpIn = true;
    }
    else
    {
        bound->channel->psm = psm;
        bound->channel->accept(scid);
        addChannel(*bound->channel, bound->handler);
    }
    if (!sdpIn)
    {
        logLine("l2cap: accepted inbound psm %#x", psm);
    }
}

void BtStack::servicePendingChannels()
{
    // Counteroffers also occur on channels opened by the peer, with no
    // configureChannel() waiter. Retry from the outer poll, never recursively.
    for (int i = -1; i < m_channelCount; ++i)
    {
        auto& ch = i < 0 ? m_sdp : *m_channels[i];
        if (ch.configRetry && !ch.configPending && ch.connDone && ch.theirCid != 0 && !ch.up && !ch.closed &&
            (ch.psm == 1 || (linkUp() && m_encOn))) sendConfiguration(ch);
    }
    for (auto& pending : m_pendingChannels)
    {
        if (pending.psm == 0) continue;
        if (!linkUp())
        {
            pending = {};
        }
        else if (m_encOn || m_encStatus != 0 || (m_authDone && m_authStatus != 0) ||
                 m_clock.nowMs() >= pending.deadline)
        {
            const auto request = pending;
            pending = {};
            if (m_encOn && m_clock.nowMs() < request.deadline)
            {
                std::uint8_t params[4];
                putLe16(params, request.psm);
                putLe16(params + 2, request.scid);
                onChannelRequest(request.id, params);
                for (auto& deferred : m_pendingChannels)
                    if (deferred.psm == request.psm) deferred.deadline = request.deadline;
            }
            else
            {
                sendSignal(0x03, request.id, {0, request.scid, 3, 0});
            }
        }
    }
}

// the answer to a channel we asked for
void BtStack::onChannelResponse(const std::uint8_t* d)
{
    L2Channel* ch = channelByTheirs(getLe16(d + 2));

    if (ch != nullptr && (ch->psm == 1 || (linkUp() && m_encOn)) && getLe16(d + 4) != 1)
    { // not pending
        ch->theirCid = getLe16(d);
        ch->result = getLe16(d + 4);
        ch->connDone = true;
    }
}

void BtStack::onConfigureRequest(std::uint8_t id, const std::uint8_t* d, std::uint16_t clen)
{
    L2Channel* ch = channelByTheirs(getLe16(d));

    if (ch == nullptr || (ch->psm != 1 && (!linkUp() || !m_encOn)))
    {
        return;
    }
    // pick up the MTU option (type 1, len 2)
    if (clen > 5)
    {
        std::uint32_t o = 4;

        do
        {
            if ((d[o] & 0x7f) == 1 && d[o + 1] == 2 && o + 4 <= clen)
            {
                ch->theirMtu = getLe16(d + o + 2);
            }
            o += 2 + d[o + 1];
        } while (o + 2 <= clen);
    }
    sendSignal(0x05, id, {ch->theirCid, 0, 0}); // configure response: successful
    ch->configured = true;
}

void BtStack::onConfigureResponse(const std::uint8_t* d, std::uint16_t length)
{
    if (length < 6) return;
    L2Channel* ch = channelByTheirs(getLe16(d));

    if (ch == nullptr)
    {
        // response for a channel opened from our side: take the newest one
        // that is connecting but not up yet
        for (int i = m_channelCount; i >= 1; i--)
        {
            L2Channel* c = m_channels[i - 1];

            if (!c->connDone || c->up)
            {
                continue;
            }
            ch = c;
            break;
        }
        if (ch == nullptr && m_channelCount > 0)
        {
            ch = m_channels[0];
        }
    }
    if (ch == nullptr || ch->closed || ch->up || ch->theirCid == 0 || (ch->psm != 1 && (!linkUp() || !m_encOn))) return;
    const unsigned result = getLe16(d + 4);
    ch->configPending = result == 4 || (getLe16(d + 2) & 1) != 0;
    if (ch->configPending || result == 0) ch->configRetry = false;
    if (result == 0)
    {
        if ((getLe16(d + 2) & 1) == 0) ch->up = true;
        return;
    }
    if (result != 1 && result != 3) return;
    // Options are bounded by this signalling command, never the surrounding ACL.
    for (unsigned at = 6; at + 2 <= length; )
    {
        const unsigned type = d[at] & 0x7f, size = d[at + 1];
        if (size > length - at - 2) return;
        if (type == 1 && size == 2 && result == 1)
        {
            const unsigned mtu = getLe16(d + at + 2);
            // The peer may reduce our receive MTU, never enlarge local storage.
            ch->receiveMtu = static_cast<std::uint16_t>(std::max(48u, std::min(L2capReassembler::kMaxPayload, mtu)));
        }
        if (result == 3 && type == 1) ch->omitMtu = true;
        at += 2 + size;
    }
    ch->configRetry = !ch->configPending;
}

void BtStack::onChannelClose(std::uint8_t id, const std::uint8_t* d)
{
    L2Channel* ch = channelByTheirs(getLe16(d));

    sendSignal(0x07, id, {getLe16(d), getLe16(d + 2)}); // disconnection response
    if (ch != nullptr && ch->theirCid != 0 && ch->theirCid == getLe16(d + 2))
    {
        ch->closed = true;
        ch->configRetry = ch->configPending = false;
        if (ch->onClosed) ch->onClosed();
        m_outgoing.erase(std::remove_if(m_outgoing.begin(), m_outgoing.end(),
                                       [ch](const Outgoing& frame) { return frame.cid == ch->theirCid; }),
                         m_outgoing.end());
        if (ch == &m_sdp)
        {
            m_sdp.theirCid = 0;
        }
    }
}

void BtStack::onEchoRequest(std::uint8_t id, const std::uint8_t* d, std::uint16_t clen)
{
    std::uint8_t rsp[280];

    if (clen > sizeof rsp - 4) // more than the answer can carry
    {
        return;
    }
    rsp[0] = 0x09;
    rsp[1] = id;
    putLe16(rsp + 2, clen);
    if (clen != 0)
    {
        std::memcpy(rsp + 4, d, clen);
    }
    send(1, rsp, clen + 4);
}

void BtStack::onInformationRequest(std::uint8_t id, const std::uint8_t* d)
{
    const std::uint16_t type = getLe16(d);

    if (type == 3)
    {
        // fixed channels: connectionless; the 12 bytes of the answer are the
        // type, the result (success) and an 8-byte mask padded with zeros
        std::uint8_t rsp[16] = {0x0b, id, 0x0c, 0, d[0], d[1], 0, 0, 2};

        send(1, rsp, sizeof rsp);
    }
    else if (type == 2)
    {
        sendSignal(0x0b, id, {type, 0, 0, 0}); // success, empty feature mask
    }
    else
    {
        sendSignal(0x0b, id, {type, 1}); // not supported
    }
}

// L2CAP signaling command handler (cid 1): one or more commands in a frame
void BtStack::signaling(const std::uint8_t* cmd, int len)
{
    int off = 0;

    while (off + 4 <= len)
    {
        const std::uint8_t code = cmd[off];
        const std::uint8_t id = cmd[off + 1];
        const std::uint16_t clen = getLe16(cmd + off + 2);
        const std::uint8_t* d = cmd + off + 4;

        if (off + 4 + clen > len)
        {
            break;
        }
        // the fixed part of each command the code below reads, or answers with
        if (clen >= minimumLength(code))
        {
            switch (code)
            {
            case 0x02:
                onChannelRequest(id, d);
                break;
            case 0x03:
                onChannelResponse(d);
                break;
            case 0x04:
                onConfigureRequest(id, d, clen);
                break;
            case 0x05:
                onConfigureResponse(d, clen);
                break;
            case 0x06:
                onChannelClose(id, d);
                break;
            case 0x07: // disconnection response
                if (L2Channel* ch = channelByTheirs(getLe16(d + 2)))
                {
                    if (ch->theirCid != 0 && ch->theirCid == getLe16(d))
                    {
                        ch->closed = true;
                        ch->configRetry = ch->configPending = false;
                    }
                }
                break;
            case 0x08:
                onEchoRequest(id, d, clen);
                break;
            case 0x0a:
                onInformationRequest(id, d);
                break;
            default:
                break;
            }
        }
        off += 4 + clen;
    }
}

void BtStack::dispatch(std::uint32_t cid, const std::uint8_t* buf, int len)
{
    for (int i = 0; i < m_channelCount; i++)
    {
        if (m_channels[i]->ourCid == cid && m_handlers[i] && linkUp() &&
            (m_channels[i]->psm == 1 || m_encOn) &&
            m_channels[i]->theirCid != 0 && !m_channels[i]->closed)
        {
            m_handlers[i](cid, buf, len);
        }
    }
}

} // namespace bluev
