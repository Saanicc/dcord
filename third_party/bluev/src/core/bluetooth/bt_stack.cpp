// SPDX-License-Identifier: GPL-3.0-or-later
// command helpers, waiting, bonds, the ACL send path and flow control
#include "core/bluetooth/bt_stack.hpp"

#include <cstring>

#include "core/bluetooth/hci_defs.hpp"
#include "core/bluetooth/names.hpp"
#include "core/bytes.hpp"
#include "core/ports/log.hpp"

namespace bluev
{

BtStack::BtStack(IHciTransport& transport, IBondStore& bonds, IUsbDirectory& usb, IFirmwareStore& firmware,
                 IClock& clock)
    : m_transport(transport), m_bondStore(bonds), m_usb(usb), m_firmware(firmware), m_clock(clock)
{
}

// ------------------------------------------------------------------
// commands
// ------------------------------------------------------------------
bool BtStack::isTarget(const std::uint8_t* address) const
{
    return std::memcmp(address, m_target.data(), 6) == 0;
}

void BtStack::clearConnectResult()
{
    m_connDone = false;
    m_connStatus = 0;
}

void BtStack::clearSecurity()
{
    m_authDone = false;
    m_authStatus = 0;
    m_encOn = false;
    m_encStatus = 0;
}

void BtStack::resetCredits()
{
    m_credits = m_creditsMax;
    m_ifHead = 0;
    m_ifCount = 0;
    m_assumedPending = 0;
}

void BtStack::dropAllLinks(std::uint32_t pauseMs)
{
    if (m_lastLinkHandle == 0 || m_retired) return;
    m_retired = false;
    sendDisconnect(m_lastLinkHandle);
    wait([this] { return m_retired; }, pauseMs, false);
}

void BtStack::sendDisconnect(std::uint16_t handle)
{
    std::uint8_t disc[3];

    putLe16(disc, handle);
    disc[2] = 0x13;
    cmd(hci::kDisconnect, disc, 3);
}

bool BtStack::cmd(std::uint16_t opcode, const std::uint8_t* params, std::uint8_t length)
{
    if (!m_transport.command(opcode, params, length))
    {
        return false;
    }

    // remember it, so that the answers to the console's own commands can be told apart
    int oldest = 0;
    for (int i = 0; i < kSentSlots; i++)
    {
        if (m_sentCommands[i].op == 0)
        {
            oldest = i;
            break;
        }
        if (m_sentCommands[i].at < m_sentCommands[oldest].at)
        {
            oldest = i;
        }
    }
    m_sentCommands[oldest].op = opcode;
    m_sentCommands[oldest].at = m_clock.nowMs();
    return true;
}

// Is this reply to a command we sent? Each sent command is matched once, within 20 s.
bool BtStack::replyIsOurs(std::uint16_t opcode)
{
    const std::uint64_t now = m_clock.nowMs();

    if (opcode == 0)
    {
        return true; // a bare "commands allowed" update
    }
    for (SentCommand& s : m_sentCommands)
    {
        if (s.op == opcode && now - s.at < 20000)
        {
            s.op = 0;
            return true;
        }
    }
    return false;
}

bool BtStack::hciSync(std::uint16_t opcode, const std::uint8_t* params, std::uint8_t length, int attempts)
{
    const int tries = attempts < 1 ? 1 : attempts;

    for (int attempt = 1; !cancelled(); attempt++)
    {
        m_ccOp = 0;
        if (!cmd(opcode, params, length))
        {
            return false;
        }
        // later tries wait longer: a controller that just woke up can be slow
        if (wait([this, opcode] { return m_ccOp == opcode; }, attempt < tries - 1 ? 1500 : 2500, false))
        {
            break;
        }
        if (attempt >= tries)
        {
            logLine("no reply to %s (%#06x)", hciOpcodeName(opcode), opcode);
            const std::string why = m_transport.describe("no-reply");
            if (!why.empty())
            {
                logLine("%s", why.c_str());
            }
            return false;
        }
    }
    return !cancelled() && m_ccLen > 5 && m_cc[5] == 0;
}

bool BtStack::wait(const std::function<bool()>& done, std::uint32_t timeoutMs, bool stopOnLinkLoss)
{
    if (refuseNestedPoll()) return false;
    if (m_waiting)
    {
        if (!m_nestedLogged)
        {
            logLine("bt: nested poll/wait refused");
            m_nestedLogged = true;
        }
        return false;
    }
    m_waiting = true;
    struct Reset { bool& flag; ~Reset() { flag = false; } } reset{m_waiting};
    const std::uint64_t deadline = m_clock.nowMs() + timeoutMs;

    while (!done())
    {
        if (cancelled()) return false;
        std::int64_t left = static_cast<std::int64_t>(deadline - m_clock.nowMs());

        if (left < 1)
        {
            return false;
        }
        if (left > 100)
        {
            left = 100;
        }
        if (!poll(static_cast<std::uint32_t>(left)))
        {
            return false;
        }
        if (stopOnLinkLoss && m_disconnected)
        {
            return false;
        }
    }
    return true;
}

bool BtStack::refuseNestedPoll()
{
    // poll() is allowed inside wait(), but no user callback may enter either.
    if (!m_polling)
    {
        return false;
    }
    if (!m_nestedLogged)
    {
        logLine("bt: nested poll/wait refused");
        m_nestedLogged = true;
    }
    return true;
}

bool BtStack::queueSend(std::uint32_t cid, const std::uint8_t* data, int length)
{
    for (int i = 0; i < m_channelCount; ++i)
        if (m_channels[i]->theirCid == cid && m_channels[i]->psm != 1 && !m_encOn) return false;
    if (length < 0 || length > maxFrame() || m_outgoing.size() >= 64 || m_disconnected)
    {
        logLine("bt: control send queue refused frame");
        return false;
    }
    m_outgoing.push_back({cid, std::vector<std::uint8_t>(data, data + length)});
    flushOutgoing();
    return true;
}

bool BtStack::drainChannel(const L2Channel& channel, std::uint32_t timeoutMs)
{
    return wait([this, &channel] {
        for (const auto& frame : m_outgoing)
            if (frame.cid == channel.theirCid) return false;
        return true;
    }, timeoutMs);
}

void BtStack::flushOutgoing()
{
    while (!m_outgoing.empty() && !m_disconnected && canSend())
    {
        const auto& frame = m_outgoing.front();
        if (!send(frame.cid, frame.data.data(), static_cast<int>(frame.data.size()), 0))
        {
            break; // USB out still busy: retry on the next outer poll.
        }
        m_outgoing.pop_front();
    }
}

// ------------------------------------------------------------------
// bonds: the link key belongs to the pair (our adapter, the device)
// ------------------------------------------------------------------
bool BtStack::hasBond(const BdAddr& peer)
{
    return m_localKnown && m_bondStore.hasKey(m_local, peer);
}

// Makes `peer` the device whose key and name are in use (empty when unknown).
void BtStack::setBond(const BdAddr& peer)
{
    m_key = BondKey{};
    m_bondStore.loadKey(m_local, peer, m_key);
    m_peerName = m_bondStore.loadName(peer);
}

std::vector<BondEntry> BtStack::bonds()
{
    if (!m_localKnown)
    {
        return {};
    }
    return m_bondStore.list(m_local);
}

// forgets the device for every adapter
void BtStack::forget(const BdAddr& peer)
{
    m_bondStore.forget(peer);
    if (m_key.have && m_key.peer == peer)
    {
        m_key = BondKey{};
    }
    logLine("forgot %s", addressText(peer).c_str());
}

// ------------------------------------------------------------------
// ACL send path and credit-based flow control
// ------------------------------------------------------------------
bool BtStack::send(std::uint32_t cid, const std::uint8_t* data, int len, std::uint32_t timeoutMs)
{
    std::uint8_t pkt[4 + 1096];
    const int total = len + 4;
    if (m_polling && timeoutMs != 0)
    {
        return queueSend(cid, data, len); // receive/tick callbacks must not wait for USB
    }

    if (len >= 0x445 || (m_aclMtu != 0 && total > static_cast<int>(m_aclMtu)))
    {
        logLine("l2cap: %d-byte frame too large to send unfragmented", len);
        return false;
    }

    putLe16(pkt, (m_handle & 0x0fff) | 0x2000); // PB: start, no flush
    putLe16(pkt + 2, total);
    putLe16(pkt + 4, len);
    putLe16(pkt + 6, cid);
    std::memcpy(pkt + 8, data, len);

    if (!m_transport.sendAcl(pkt, len + 8, timeoutMs))
    {
        if (m_transport.aclOutBusy())
        {
            const auto now = m_clock.nowMs();
            if (!m_busyLogged || now - m_busyLogAt >= 1000)
            {
                m_busyLogged = true;
                m_busyLogAt = now;
                const auto age = m_ifCount > 0 ? now - m_inflight[m_ifHead] : 0;
                const char* channel = cid == 1 ? "signaling" : "unregistered";
                for (int i = 0; i < m_channelCount; ++i)
                    if (m_channels[i]->theirCid == cid) channel = m_channels[i]->name;
                logLine("hci: ACL out still busy: in-flight=%d credits=%d oldest=%llu ms queue=%zu channel=%s cid=%#x",
                        m_ifCount, m_credits, static_cast<unsigned long long>(age), m_outgoing.size(),
                        channel, static_cast<unsigned>(cid));
            }
        }
        return false;
    }

    m_credits--;
    m_sent++;

    pushInFlight(m_clock.nowMs());
    return true;
}

// the ring of send times; when it is full the oldest entry is dropped
void BtStack::pushInFlight(std::uint64_t sentAt)
{
    if (m_ifCount == kInFlightSlots)
    {
        popInFlight();
    }
    m_inflight[(m_ifCount + m_ifHead) % kInFlightSlots] = sentAt;
    m_ifCount++;
}

void BtStack::popInFlight()
{
    m_ifHead = (m_ifHead + 1) % kInFlightSlots;
    m_ifCount--;
}

// Credits > 0 and at most 5 unconfirmed packets in flight (one under the
// RTL8761BU's 6 buffers). A packet with no completion report after 150 ms is
// assumed complete (completionsAssumed()).
//
// History: 6 in flight with completions assumed after 31 ms overfed the
// RTL8761BU into 1 s ACL-out stalls and link loss (2026-11-24). Earlier,
// 3 in flight / 100 ms capped the stream near 40 packets/s on the Slim's
// controller (needs 49-53) and trimmed ~20 ms every 10 s. ponytail: 5 / 150 ms
// sits between the two; watch "trimmed" and "completions assumed".
bool BtStack::canSend()
{
    const std::uint64_t now = m_clock.nowMs();

    while (m_ifCount > 0 && (m_ifCount >= 5 || m_credits <= 0) && now - m_inflight[m_ifHead] >= 150)
    {
        popInFlight();
        if (m_credits < m_creditsMax)
        {
            m_credits++;
        }
        m_assumed++;
        m_assumedPending++; // the real report for it is still to come
        // A report that never comes must not eat real ones forever: the
        // controller cannot hold more unreported packets than it has buffers.
        if (m_creditsMax > 0 && m_assumedPending > m_creditsMax)
        {
            m_assumedPending = m_creditsMax;
        }
    }
    return m_credits > 0 && m_ifCount < 5;
}

} // namespace bluev
