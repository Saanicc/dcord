// SPDX-License-Identifier: GPL-3.0-or-later
// the HCI event / ACL dispatcher (poll)
#include <algorithm>
#include <cstdio>
#include <cstring>

#include "core/bluetooth/bt_stack.hpp"
#include "core/bluetooth/device_filter.hpp"
#include "core/bluetooth/hci_defs.hpp"
#include "core/bluetooth/names.hpp"
#include "core/bluetooth/sdp_server.hpp"
#include "core/bytes.hpp"
#include "core/ports/log.hpp"

namespace bluev
{

namespace
{
constexpr int kPacketMax = 0x44c;
}

bool BtStack::poll(std::uint32_t timeoutMs)
{
    if (refuseNestedPoll())
    {
        return false;
    }
    m_polling = true;
    struct Reset { bool& flag; ~Reset() { flag = false; } } reset{m_polling};
    std::uint8_t evt[kPacketMax] = {};
    std::uint8_t acl[kPacketMax] = {};
    int n;

    m_transport.pump(timeoutMs);
    if (m_transport.failed())
    {
        m_disconnected = true;
        clearSecurity();
        m_outgoing.clear();
        m_earlyAcl.clear();
        m_reassembler.reset();
        for (auto& pending : m_pendingChannels) pending = {};
        for (int i = 0; i < m_channelCount; ++i)
        {
            m_channels[i]->closed = true;
            if (m_channels[i]->onClosed) m_channels[i]->onClosed();
        }
        return false;
    }

    while ((n = m_transport.nextEvent(evt, kPacketMax)) > 0)
    {
        handleEvent(evt, n);
    }

    // Replay only after HCI identifies our handle; handleAcl rejects other links.
    if (m_connDone)
    {
        while (!m_earlyAcl.empty())
        {
            auto packet = std::move(m_earlyAcl.front());
            m_earlyAcl.pop_front();
            if (linkUp()) handleAcl(packet.data(), static_cast<int>(packet.size()));
        }
    }
    // ACL side: L2CAP reassembly and dispatch
    while ((n = m_transport.nextAcl(acl, kPacketMax)) >= 1)
    {
        handleAcl(acl, n);
    }

    servicePendingChannels();
    flushOutgoing();
    for (int i = 0; i < m_channelCount; ++i)
        if (m_channels[i]->onWritable) m_channels[i]->onWritable();
    flushOutgoing();

    // the once a second callback (setTick)
    if (m_tick)
    {
        const std::uint64_t now = m_clock.nowMs();

        if (now - m_lastTick >= 1000)
        {
            m_lastTick = now;
            m_tick();
            flushOutgoing();
        }
    }
    return true;
}

bool BtStack::isOurLink(const std::uint8_t* e) const
{
    return m_connDone && m_connStatus == 0 && m_handle == (getLe16(e + 1) & 0xfff);
}

// Inquiry results: up to e[0] records of 14 bytes; the RSSI variant carries the
// signal strength in the last byte of each.
void BtStack::onInquiryResults(const std::uint8_t* e, int len, bool withRssi)
{
    if (len < 1 || 1 + e[0] * 14 > len)
    {
        return;
    }
    for (int i = 0; i < e[0]; i++)
    {
        onInquiryRecord(e + 1 + i * 14, withRssi ? static_cast<std::int8_t>(e[14 + i * 14]) : -128, nullptr, 0);
    }
}

// The next four answer the pairing procedure of the device we deal with.
void BtStack::onPinCodeRequest(const std::uint8_t* e)
{
    std::uint8_t rep[23];

    if (!isTarget(e))
    {
        return;
    }
    logLine("PIN code requested, replying 0000");
    std::memset(rep, 0, sizeof rep);
    std::memcpy(rep, e, 6);
    rep[6] = 4;
    rep[7] = rep[8] = rep[9] = rep[10] = '0';
    cmd(hci::kPinCodeReply, rep, 23);
}

void BtStack::onLinkKeyRequest(const std::uint8_t* e)
{
    std::uint8_t rep[22];

    if (!isTarget(e))
    {
        return;
    }
    if (!m_key.have || std::memcmp(m_key.peer.data(), e, 6) != 0)
    {
        logLine("no stored key: pairing");
        cmd(hci::kLinkKeyNegReply, e, 6);
    }
    else
    {
        std::memcpy(rep, e, 6);
        std::memcpy(rep + 6, m_key.key.data(), 16);
        cmd(hci::kLinkKeyReply, rep, 22);
    }
}

void BtStack::onIoCapabilityRequest(const std::uint8_t* e)
{
    std::uint8_t rep[9];

    if (!isTarget(e))
    {
        return;
    }
    std::memcpy(rep, e, 6);
    rep[6] = 3; // NoInputNoOutput
    rep[7] = 0; // no OOB
    rep[8] = 4; // MITM not required
    cmd(hci::kIoCapabilityReply, rep, 9);
}

void BtStack::onUserConfirmRequest(const std::uint8_t* e)
{
    if (isTarget(e))
    {
        cmd(hci::kUserConfirmReply, e, 6);
    }
}

// the first few vendor events of the chip, raw, to see what it sends
void BtStack::onVendorEvent(const std::uint8_t* evt, int n)
{
    char dump[128];
    int off = 0;
    int m = n - 1;

    if (m_vendorDumps >= 5)
    {
        return;
    }
    m_vendorDumps++;
    if (m > 0x1f)
    {
        m = 0x1f;
    }
    for (int k = 0; k < m + 1; k++)
    {
        off += std::snprintf(dump + off, 0x61 - off, "%02x ", evt[k]);
    }
    logLine("chip vendor event, raw (%d bytes): %s", n, dump);
}

void BtStack::handleEvent(const std::uint8_t* evt, int n)
{
    if (n < 2 || evt[1] > n - 2)
    {
        return;
    }
    const int len = evt[1];
    n = len + 2;
    const std::uint8_t* e = evt + 2; // skip code+len
    int minimum = 0;
    switch (evt[0])
    {
    case 0x01: minimum = 1; break;
    case 0x02: case 0x13: case 0x22: minimum = 1; break;
    case 0x03: minimum = 11; break;
    case 0x04: minimum = 10; break;
    case 0x05: case 0x08: case 0x0f: minimum = 4; break;
    case 0x0e: minimum = 3; break;
    case 0x06: minimum = 3; break;
    case 0x16: case 0x17: case 0x31: minimum = 6; break;
    case 0x18: minimum = 23; break;
    case 0x2c: minimum = 17; break;
    case 0x2d: minimum = 9; break;
    case 0x2f: minimum = 255; break;
    case 0x33: minimum = 10; break;
    }
    if (len < minimum || (evt[0] == 0x13 && 1 + e[0] * 4 > len))
    {
        return;
    }

    switch (evt[0])
    {
    case 0x01: // inquiry complete
        m_inqDone = true;
        break;
    case 0x02:
        onInquiryResults(e, len, false);
        break;
    case 0x03:
        onConnectionComplete(e);
        break;
    case 0x04:
        onConnectionRequest(e);
        break;
    case 0x05:
        onDisconnectionComplete(e);
        break;
    case 0x06:
        onAuthenticationComplete(e);
        break;
    case 0x08:
        onEncryptionChange(e);
        break;
    case 0x0e:
        onCommandComplete(evt, n);
        break;
    case 0x0f:
        onCommandStatus(e);
        break;
    case 0x13:
        onCompletedPackets(e, n);
        break;
    case 0x16:
        onPinCodeRequest(e);
        break;
    case 0x17:
        onLinkKeyRequest(e);
        break;
    case 0x18:
        onLinkKeyNotification(e);
        break;
    case 0x22: // inquiry result with RSSI
        onInquiryResults(e, len, true);
        break;
    case 0x2c: // synchronous connection complete (HFP probe)
        onSyncConnectionComplete(e);
        break;
    case 0x2d:
        logLine("sco: connection changed: status %u, handle %#x, tx interval %u, rx %u tx %u", e[0], getLe16(e + 1),
                e[3], getLe16(e + 5), getLe16(e + 7));
        break;
    case 0x2f: // extended inquiry result
        onInquiryRecord(e + 1, static_cast<std::int8_t>(e[14]), e + 15, n - 0x11);
        break;
    case 0x31:
        onIoCapabilityRequest(e);
        break;
    case 0x33:
        onUserConfirmRequest(e);
        break;
    case 0xff:
        onVendorEvent(evt, n);
        break;
    default:
        break;
    }
}

void BtStack::onConnectionComplete(const std::uint8_t* e)
{
    const BdAddr peer = addressFrom(e + 3);

    if (m_explicitPeer && peer != m_target)
    {
        if (e[0] == 0) sendDisconnect(getLe16(e + 1) & 0xfff);
        return;
    }
    // a paired device that dialed in while we were busy with something else
    // still counts
    if (e[0] == 0 && !m_connDone && peer != m_target && hasBond(peer))
    {
        m_target = peer;
        setBond(peer);
    }
    if (peer == m_target && (e[0] != 0x0b || !m_connDone))
    {
        m_connDone = true;
        m_handle = getLe16(e + 1) & 0xfff;
        m_connStatus = e[0];
        if (e[0] == 0)
        { // a fresh link: clean slate
            m_lastLinkPeer = peer;
            m_lastLinkHandle = m_handle;
            m_retired = false;
            m_connGen++;
            m_disconnected = false;
            clearSecurity();
            m_outgoing.clear();
            for (auto& pending : m_pendingChannels) pending = {};
            m_reassembler.reset();
            m_sdp.reset();
            for (int i = 0; i < m_channelCount; ++i)
            {
                m_channels[i]->reset();
                if (m_channels[i]->onClosed) m_channels[i]->onClosed();
            }
            resetCredits();
            logLine("connection complete: handle %#05x", m_handle);
        }
        else
        {
            logLine("connection complete: %s (status %#04x)", hciStatusName(e[0]), e[0]);
        }
    }
}

void BtStack::onConnectionRequest(const std::uint8_t* e)
{
    const BdAddr peer = addressFrom(e);
    bool accept;

    if (e[9] != 0x01) // ACL only
    {
        logLine("sco: the device asks for a voice link (link type %u); not answered", e[9]);
        return;
    }
    if (m_explicitPeer && peer != m_target) return;
    if ((m_key.have && m_key.peer == peer) || peer == m_target)
    {
        m_target = peer;
        accept = true;
    }
    else
    {
        // only devices paired before may dial in
        const std::uint32_t cls = getLe24(e + 6);

        if (hasBond(peer))
        {
            m_target = peer;
            setBond(peer);
            accept = true;
        }
        else
        {
            const long count = m_foreignRequests.fetch_add(1) + 1;

            logLine("inbound connection from %s (%s, class %06x) "
                    "ignored: not paired with this adapter, #%ld",
                    addressText(peer).c_str(), deviceClassName(cls), cls, count);
            accept = false;
        }
    }
    if (accept)
    {
        std::uint8_t rep[7];

        logLine("the device is connecting to us by itself");
        std::memcpy(rep, e, 6);
        // Role: 0 = become the master of this link, 1 = stay the slave. As the
        // slave of the speaker's link while being the master of the console's
        // controllers, the chip has to share its time between two piconets.
        rep[6] = 0;
        cmd(hci::kAcceptConnReq, rep, 7);
    }
}

void BtStack::onDisconnectionComplete(const std::uint8_t* e)
{
    if (e[0] == 0 && (getLe16(e + 1) & 0xfff) == m_lastLinkHandle) m_retired = true;
    if (m_scoHandle != 0 && (getLe16(e + 1) & 0xfff) == m_scoHandle)
    {
        m_scoHandle = 0;
        m_scoDone = false;
        m_scoStatus = -1;
        return; // SCO loss must leave the ACL/A2DP session alive
    }
    if (isOurLink(e))
    {
        logLine("disconnected: %s (reason %#04x)", hciStatusName(e[3]), e[3]);
        m_disconnected = true;
        clearSecurity();
        m_outgoing.clear();
        for (auto& pending : m_pendingChannels) pending = {};
        m_earlyAcl.clear();
        m_reassembler.reset();
        m_sdp.reset();
        for (int i = 0; i < m_channelCount; ++i)
        {
            m_channels[i]->closed = true;
            if (m_channels[i]->onClosed) m_channels[i]->onClosed();
        }
    }
    else
    {
        logLine("another link closed: handle %#05x, %s (reason %#04x)", getLe16(e + 1) & 0xfff, hciStatusName(e[3]),
                e[3]);
    }
}

void BtStack::onAuthenticationComplete(const std::uint8_t* e)
{
    if (!isOurLink(e))
    {
        return;
    }
    m_authDone = true;
    m_authStatus = e[0];
    if (e[0] == 0)
    {
        logLine("authentication complete");
    }
    else
    {
        logLine("authentication failed: %s (status %#04x)", hciStatusName(e[0]), e[0]);
    }
}

void BtStack::onEncryptionChange(const std::uint8_t* e)
{
    if (!isOurLink(e))
    {
        return;
    }
    m_reassembler.reset();
    m_encStatus = e[0];
    m_encOn = m_encStatus == 0 && e[3] != 0;
    if (!m_encOn)
    {
        m_outgoing.clear();
        for (int i = 0; i < m_channelCount; ++i)
            if (m_channels[i]->psm != 1 && m_channels[i]->onClosed) m_channels[i]->onClosed();
    }
    logLine("encryption change: %s, %s", hciStatusName(e[0]), e[3] ? "on" : "off");
}

void BtStack::noteForeignReply(std::uint16_t op, unsigned status)
{
    if (!replyIsOurs(op) && m_systemReplies < 50)
    {
        m_systemReplies++;
        logLine("the console's own command answered: %s (%#06x), status %#04x", hciOpcodeName(op), op, status);
    }
}

void BtStack::onCommandComplete(const std::uint8_t* evt, int n)
{
    const std::uint8_t* e = evt + 2;
    const std::uint16_t op = getLe16(e + 1);

    if (n >= 6)
    {
        noteForeignReply(op, e[3]);
    }
    if (op == hci::kRoleDiscovery && n >= 9 && e[3] == 0)
    {
        logLine("link role: handle %#05x, we are the %s", getLe16(e + 4) & 0xfff, e[6] == 0 ? "master" : "slave");
    }
    m_ccOp = op;
    m_ccLen = n > 1099 ? 1100 : static_cast<std::uint32_t>(n);
    std::memcpy(m_cc, evt, m_ccLen);
}

void BtStack::onCommandStatus(const std::uint8_t* e)
{
    const std::uint16_t op = getLe16(e + 2);
    const std::uint32_t status = e[0];

    noteForeignReply(op, e[0]);
    if (status != 0)
    {
        if (op == hci::kAuthRequested)
        {
            m_authDone = true;
            m_authStatus = static_cast<int>(status);
        }
        else if (op == hci::kCreateConn)
        {
            m_connDone = true;
            m_connStatus = static_cast<int>(status);
        }
        else if (op == 0x0428)
        {
            logLine("sco: setup refused at once, status %#x", status);
            m_scoDone = true;
            m_scoStatus = static_cast<int>(status);
        }
    }
}

void BtStack::onCompletedPackets(const std::uint8_t* e, int n)
{
    const int before = m_credits;
    for (int i = 0; i < e[0]; i++)
    {
        const std::uint8_t* r = e + 1 + i * 4;

        if (4 * i > n - 7)
        {
            break;
        }
        const std::uint16_t h = getLe16(r);
        const std::uint16_t cnt = getLe16(r + 2);

        if (m_connStatus == 0 && m_connDone && m_handle == (h & 0xfff))
        {
            // reports for completions canSend() already assumed change nothing
            const int late = std::min<int>(cnt, m_assumedPending);

            m_assumedPending -= late;
            m_credits += cnt - late;
            m_reported += cnt;
            for (int j = late; j < cnt; j++)
            {
                if (m_ifCount == 0)
                {
                    break;
                }
                popInFlight();
            }
        }
        else
        {
            m_otherCompleted += cnt;
        }
    }
    if (m_creditsMax != 0 && m_credits > m_creditsMax)
    {
        m_credits = m_creditsMax;
    }
    if (before == 0 && m_credits > 0)
        logLine("hci: completed packets restored credits 0 -> %d, in-flight=%d", m_credits, m_ifCount);
}

void BtStack::onLinkKeyNotification(const std::uint8_t* e)
{
    bool junk = false;

    if (!isTarget(e))
    {
        return;
    }
    m_key.peer = addressFrom(e);
    std::memcpy(m_key.key.data(), e + 6, 16);
    m_key.type = e[22];
    m_key.have = true;

    for (const BtDevice& d : m_devices)
    {
        if (d.address == m_key.peer)
        {
            junk = isJunkDevice(d.classOfDevice, d.name);
            break;
        }
    }
    if (junk)
    {
        logLine("not saving key for TV/speaker %s", addressText(m_key.peer).c_str());
        m_bondStore.removeKey(m_local, m_key.peer);
        m_key = BondKey{};
        return;
    }
    if (!m_bondStore.saveKey(m_local, m_key))
    {
        logLine("link key: cannot write the key of %s", addressText(m_key.peer).c_str());
        return;
    }
    logLine("paired with %s, key saved", addressText(m_key.peer).c_str());
}

void BtStack::handleAcl(const std::uint8_t* acl, int n)
{
    if (n < 4)
    {
        return;
    }
    const std::uint16_t hf = getLe16(acl);
    const std::uint16_t dlen = getLe16(acl + 2);
    const std::uint8_t* pl = acl + 4;

    // ACL and event endpoints can complete out of order. Do not signal with
    // handle zero or adopt the console's unrelated ACL traffic as our link.
    if (!m_connDone)
    {
        if (dlen + 4 <= n && m_earlyAcl.size() < 16)
            m_earlyAcl.emplace_back(acl, acl + n);
        return;
    }
    if ((hf & 0xfff) != m_handle && m_connDone)
    {
        m_otherAcl++;
    }
    if ((!m_connDone || (hf & 0xfff) == m_handle) && dlen + 4 <= n)
    {
        if (!m_reassembler.feed(hf, pl, dlen))
        {
            return;
        }

        const std::uint16_t cid = m_reassembler.cid();
        const std::uint8_t* payload = m_reassembler.payload();
        const int len = m_reassembler.payloadLength();

        if (cid == 1)
        {
            signaling(payload, len);
        }
        else if (cid == 0x50)
        {
            std::uint8_t out[512];
            const int r = handleSdpRequest(payload, static_cast<std::uint32_t>(len), out, 512);

            if (r > 0 && m_sdp.theirCid != 0)
            {
                send(m_sdp.theirCid, out, r);
            }
        }
        else
        {
            dispatch(cid, payload, len);
        }
        m_reassembler.release();
    }
}

} // namespace bluev
