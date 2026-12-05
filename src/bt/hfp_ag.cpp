// SPDX-License-Identifier: AGPL-3.0-or-later
#include "hfp_ag.hpp"
#include "hfp_sdp.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "core/bytes.hpp"
#include "core/hfp/iso.hpp"
#include "core/ports/log.hpp"
extern "C" {
#include "prefs.h"
}

using namespace bluev;

namespace
{

constexpr std::uint16_t kRfcommPsm = 0x0003;
constexpr std::uint8_t kSabm = 0x2f, kUa = 0x63, kDm = 0x0f, kDisc = 0x43, kUih = 0xef, kPf = 0x10;
constexpr std::uint8_t kPn = 0x20, kMsc = 0x38, kRpn = 0x24, kRls = 0x14, kTest = 0x08, kNsc = 0x04;

int codecNumber(const std::string& token)
{
    if (token.empty()) return 0;
    int number = 0;
    for (char digit : token)
    {
        if (digit < '0' || digit > '9') return 0;
        number = number * 10 + digit - '0';
        if (number > 65535) return 0; // HFP: unknown codec IDs must be accepted (AirPods list 256)
    }
    return number;
}

// TS 07.10 frame check: CRC-8, reversed polynomial 0xe0
std::uint8_t fcs(const std::uint8_t* p, int n)
{
    static std::uint8_t table[256];
    static bool ready = false;

    if (!ready)
    {
        for (int i = 0; i < 256; i++)
        {
            std::uint8_t c = static_cast<std::uint8_t>(i);
            for (int k = 0; k < 8; k++)
            {
                c = (c & 1) ? static_cast<std::uint8_t>((c >> 1) ^ 0xe0) : static_cast<std::uint8_t>(c >> 1);
            }
            table[i] = c;
        }
        ready = true;
    }
    std::uint8_t f = 0xff;
    for (int i = 0; i < n; i++)
    {
        f = table[f ^ p[i]];
    }
    return static_cast<std::uint8_t>(0xff - f);
}

std::string printable(const std::string& s)
{
    std::string out;
    for (char c : s)
    {
        out += c == '\r' ? std::string("\\r") : c == '\n' ? std::string("\\n") : std::string(1, c);
    }
    return out;
}

} // namespace

void HfpAg::reset()
{
    m_ch.reset();
    m_dlci = 0;
    m_dlciOpen = false;
    m_creditFlow = false;
    m_theirCredits = 0;
    m_received = 0;
    m_pendingText.clear();
    m_line.clear();
    m_lineOverflow = false;
    m_slc = false;
    m_hfFeatures = 0;
    m_initiator = false;
    std::memset(m_ua, 0, sizeof m_ua);
    m_pnDone = false;
    m_outAttempted = false;
    m_sdpOut.reset();
    m_sdpReply.clear();
    m_codecs.clear();
    m_haveBac = false;
    m_allowWide = true;
    m_codecLocked = m_codecDirty = false;
    m_codec = m_offeredCodec = 0;
    m_wideAvailable = false;
}

void HfpAg::listen()
{
    m_bt.bindInbound(kRfcommPsm, m_ch, [this](std::uint32_t, const std::uint8_t* d, int n) { onFrame(d, n); });
}

// C/R bits (TS 07.10): commands and UIH frames carry 1 from the initiator (who
// sent the first SABM), responses carry the opposite.
bool HfpAg::sendFrame(std::uint8_t dlci, std::uint8_t control, bool cr, const std::uint8_t* data, int length,
                         int credits)
{
    std::uint8_t b[700];
    int k = 0;

    b[k++] = static_cast<std::uint8_t>((dlci << 2) | (cr ? 2 : 0) | 1);
    b[k++] = control;
    if (length < 128)
    {
        b[k++] = static_cast<std::uint8_t>((length << 1) | 1);
    }
    else
    {
        b[k++] = static_cast<std::uint8_t>((length & 0x7f) << 1);
        b[k++] = static_cast<std::uint8_t>(length >> 7);
    }
    if (credits >= 0)
    {
        b[k++] = static_cast<std::uint8_t>(credits);
    }
    if (length > 0)
    {
        std::memcpy(b + k, data, static_cast<std::size_t>(length));
        k += length;
    }
    // UIH: address and control only; the others include the length
    b[k] = fcs(b, (control & ~kPf) == kUih ? 2 : 3);
    k++;
    return m_bt.queueSend(m_ch.theirCid, b, k);
}

void HfpAg::sendMcc(std::uint8_t type, bool command, const std::uint8_t* data, int length)
{
    std::uint8_t m[64];

    if (length < 0 || length > static_cast<int>(sizeof m) - 2)
    {
        return;
    }
    m[0] = static_cast<std::uint8_t>((type << 2) | (command ? 2 : 0) | 1);
    m[1] = static_cast<std::uint8_t>((length << 1) | 1);
    std::memcpy(m + 2, data, static_cast<std::size_t>(length));
    sendFrame(0, kUih, m_initiator, m, length + 2);
}

void HfpAg::sendText(const std::string& text)
{
    if (m_pendingText.size() >= 64)
    {
        logLine("hfp: response queue full");
        return;
    }
    m_pendingText.push_back(text);
    flushText();
}

void HfpAg::flushText()
{
    if (m_ch.closed || m_bt.linkLost())
    {
        discardPending();
        return;
    }
    while (!m_pendingText.empty() && (!m_creditFlow || m_theirCredits > 0))
    {
        const std::string& text = m_pendingText.front();
        const int credits = m_creditFlow && m_received > 0 ? std::min(m_received, 255) : -1;
        if (!sendFrame(m_dlci, credits >= 0 ? kUih | kPf : kUih, m_initiator,
                  reinterpret_cast<const std::uint8_t*>(text.data()), static_cast<int>(text.size()), credits)) break;
        if (credits >= 0) m_received -= credits;
        if (m_creditFlow) m_theirCredits--;
        logLine("hfp: > %s", printable(text).c_str());
        m_pendingText.pop_front();
    }
    if (m_creditFlow && m_received >= 4)
    {
        const int credits = std::min(m_received, 255);
        if (sendFrame(m_dlci, kUih | kPf, m_initiator, nullptr, 0, credits)) m_received -= credits;
    }
}

void HfpAg::discardPending()
{
    m_pendingText.clear();
    m_received = m_theirCredits = 0;
    m_dlciOpen = m_slc = false;
    m_line.clear();
    m_lineOverflow = false;
    m_hfFeatures = 0;
    m_codecs.clear();
    m_haveBac = false;
    m_allowWide = true;
    m_codecLocked = m_codecDirty = false;
    m_codec = m_offeredCodec = 0;
    m_wideAvailable = false;
    m_creditFlow = false;
    m_pnDone = false;
    std::memset(m_ua, 0, sizeof m_ua);
}

void HfpAg::reply(const std::string& text)
{
    sendText("\r\n" + text + "\r\n");
}

void HfpAg::ok()
{
    reply("OK");
}

void HfpAg::onFrame(const std::uint8_t* d, int n)
{
    if (n < 4)
    {
        return;
    }
    const std::uint8_t dlci = d[0] >> 2;
    const std::uint8_t control = d[1] & static_cast<std::uint8_t>(~kPf);
    const bool pf = (d[1] & kPf) != 0;
    int length, header;

    if (d[2] & 1)
    {
        length = d[2] >> 1;
        header = 3;
    }
    else
    {
        length = (d[2] >> 1) | (d[3] << 7);
        header = 4;
    }

    const int credit = control == kUih && dlci != 0 && pf && m_creditFlow ? 1 : 0;
    if (header + length + credit + 1 > n)
    {
        return;
    }

    switch (control)
    {
    case kSabm:
        logLine("rfcomm: SABM dlci %u", dlci);
        sendFrame(dlci, kUa | kPf, !m_initiator, nullptr, 0);
        if (dlci != 0)
        {
            m_dlci = dlci;
            m_dlciOpen = true;
            const std::uint8_t msc[2] = {static_cast<std::uint8_t>((dlci << 2) | 2 | 1), 0x8d};
            sendMcc(kMsc, true, msc, 2);
        }
        break;
    case kDisc:
        logLine("rfcomm: DISC dlci %u", dlci);
        sendFrame(dlci, kUa | kPf, !m_initiator, nullptr, 0);
        if (dlci == 0 || dlci == m_dlci)
        {
            discardPending();
        }
        break;
    case kUa:
    case kDm:
        logLine("rfcomm: %s dlci %u", control == kUa ? "UA" : "DM", dlci);
        if (control == kUa && dlci < 64)
        {
            m_ua[dlci] = true;
        }
        break;
    case kUih: {
        const std::uint8_t* p = d + header;
        if (dlci == 0)
        {
            onMcc(p, length);
            break;
        }
        if (pf && m_creditFlow)
        {
            m_theirCredits += p[0];
            flushText();
            p++;
        }
        if (length > 0)
        {
            m_received++;
            for (int i = 0; i < length; i++)
            {
                const char c = static_cast<char>(p[i]);
                if (c == '\r' || c == '\n')
                {
                    if (!m_lineOverflow && !m_line.empty())
                    {
                        onAt(m_line);
                    }
                    m_line.clear();
                    m_lineOverflow = false;
                }
                else if (c != '\n' && !m_lineOverflow)
                {
                    if (m_line.size() >= 1024)
                    {
                        m_line.clear();
                        m_lineOverflow = true; // discard through the next command terminator
                    }
                    else
                    {
                        m_line += c;
                    }
                }
            }
        }
        flushText(); // also retry standalone credit returns after queue pressure
        break;
    }
    default:
        logLine("rfcomm: frame %#x dlci %u", d[1], dlci);
    }
}

void HfpAg::onMcc(const std::uint8_t* p, int n)
{
    if (n < 2)
    {
        return;
    }
    const bool command = (p[0] & 2) != 0;
    const std::uint8_t type = p[0] >> 2;
    const int length = p[1] >> 1;
    if (!(p[0] & 1))
    {
        return;
    }
    if (command && type != kPn && type != kMsc && type != kRls && type != kTest && type != kRpn)
    {
        // NSC only needs the type, even when its payload length encoding is unsupported.
        const std::uint8_t r[1] = {p[0]};
        sendMcc(kNsc, false, r, 1);
        return;
    }
    if (!(p[1] & 1) || length > n - 2)
    {
        return;
    }
    if (length > 62)
    {
        // A complete command too long to echo (TEST) gets "not supported"; responses stay silent.
        if (command)
        {
            const std::uint8_t r[1] = {p[0]};
            sendMcc(kNsc, false, r, 1);
        }
        return;
    }
    const std::uint8_t* v = p + 2;
    if ((type == kPn && length != 8) ||
        ((type == kMsc || type == kRls) && length < 2) ||
        (type == kRpn && length != 1 && length != 8))
    {
        return;
    }

    logLine("rfcomm: mcc type %#x %s, %d bytes", type, command ? "command" : "response", length);
    if (!command)
    {
        if (type == kPn && length >= 8)
        {
            m_creditFlow = (v[1] & 0xf0) == 0xe0;
            m_theirCredits = v[7];
            m_pnDone = true;
            logLine("rfcomm: PN answer dlci %u, flow %#x, mtu %u, credits %u", v[0], v[1], getLe16(v + 4), v[7]);
        }
        return;
    }
    switch (type)
    {
    case kPn: {
        std::uint8_t r[8];
        std::memcpy(r, v, 8);
        if ((v[1] & 0xf0) == 0xf0)
        {
            m_creditFlow = true;
            r[1] = 0xe0;
            m_theirCredits = v[7];
        }
        else
        {
            r[1] = 0;
        }
        r[3] = 0;
        const int theirMtu = getLe16(v + 4);
        const int ours = m_bt.maxFrame() - 6 < 330 ? m_bt.maxFrame() - 6 : 330;
        putLe16(r + 4, static_cast<unsigned>(theirMtu < ours ? theirMtu : ours));
        r[6] = 0;
        r[7] = 7; // our credits for them
        logLine("rfcomm: PN dlci %u, flow %#x, mtu %d (we use %u), their credits %u", v[0], v[1], theirMtu,
                getLe16(r + 4), v[7]);
        sendMcc(kPn, false, r, 8);
        break;
    }
    case kMsc:
    case kRls:
    case kTest:
        sendMcc(type, false, v, length);
        break;
    case kRpn: {
        if (length == 1)
        {
            const std::uint8_t r[8] = {v[0], 0x03, 0x03, 0x00, 0x11, 0x13, 0xff, 0x3f}; // 9600 8N1
            sendMcc(kRpn, false, r, 8);
        }
        else
        {
            sendMcc(kRpn, false, v, length);
        }
        break;
    }
    default: {
        const std::uint8_t r[1] = {p[0]};
        sendMcc(kNsc, false, r, 1);
    }
    }
}

void HfpAg::onAt(const std::string& input)
{
    // Normalize command spelling only. Text arguments retain case and spacing.
    const auto first = input.find_first_not_of(" \t");
    const auto equal = input.find('=');
    const auto end = equal == std::string::npos ? input.size() : equal;
    std::string line;
    if (first != std::string::npos)
        for (auto i = first; i < end; ++i)
        {
            const char c = input[i];
            if (c != ' ' && c != '\t') line += c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c;
        }
    if (equal != std::string::npos) line += input.substr(equal);

    const auto query = line.find('=');
    if (query != std::string::npos &&
        (line.compare(0, query, "AT+CIND") == 0 || line.compare(0, query, "AT+CHLD") == 0 ||
         line.compare(0, query, "AT+BIND") == 0))
    {
        const auto at = line.find_first_not_of(" \t", query + 1);
        if (at != std::string::npos && line[at] == '?' && line.find_first_not_of(" \t", at + 1) == std::string::npos)
            line = line.substr(0, query + 1) + "?";
    }
    logLine("hfp: < %s", input.c_str());
    if (line.rfind("AT+BRSF=", 0) == 0)
    {
        m_hfFeatures = static_cast<std::uint32_t>(std::strtoul(line.c_str() + 8, nullptr, 10));
        reply("+BRSF: 512"); // codec negotiation: CVSD and mSBC
        ok();
    }
    else if (line.rfind("AT+BAC=", 0) == 0)
    {
        // Lenient by design: headsets list vendor and future codec IDs (AirPods: 127..130,
        // 255, 256). Skip anything unparsable, use only CVSD (always) and mSBC, never refuse.
        const auto codecs = line.substr(7);
        bool wideAvailable = false;
        std::size_t at = 0;
        while (at <= codecs.size())
        {
            auto end = codecs.find(',', at);
            if (end == std::string::npos) end = codecs.size();
            auto token = codecs.substr(at, end - at);
            const auto first = token.find_first_not_of(" \t");
            token = first == std::string::npos ? std::string() : token.substr(first, token.find_last_not_of(" \t") - first + 1);
            if (codecNumber(token) == 2) wideAvailable = true;
            at = end + 1;
        }
        m_codecs = codecs;
        m_haveBac = true;
        const bool changed = m_wideAvailable != wideAvailable;
        m_wideAvailable = wideAvailable;
        ok();
        if (changed)
        {
            if (m_codecLocked || m_bt.scoHandle() != 0) m_codecDirty = true;
            else if (m_codec || m_offeredCodec)
            {
                m_codec = 0;
                m_offeredCodec = m_allowWide && wideAvailable ? 2 : 1;
                reply(m_offeredCodec == 2 ? "+BCS: 2" : "+BCS: 1");
            }
        }
    }
    else if (line.rfind("AT+BCS=", 0) == 0)
    {
        auto token = line.substr(7);
        const auto first = token.find_first_not_of(" \t");
        token = first == std::string::npos ? "" : token.substr(first, token.find_last_not_of(" \t") - first + 1);
        const int codec = codecNumber(token);
        if (codec == 1 || codec == 2)
        {
            // An unsolicited supported selection also establishes negotiation.
            if (!m_haveBac && codec == 2) m_wideAvailable = true;
            m_haveBac = true;
            ok();
            const bool locked = m_codecLocked || m_bt.scoHandle() != 0;
            if (locked || (codec == 2 && (!m_wideAvailable || !m_allowWide)))
            {
                const int offered = locked && m_codec ? m_codec : 1;
                m_offeredCodec = offered;
                if (codec != offered) reply(offered == 2 ? "+BCS: 2" : "+BCS: 1");
            }
            else m_codec = m_offeredCodec = codec; // includes late answers and duplicates
        }
        else
        {
            ok();
            if (!m_offeredCodec) m_offeredCodec = m_allowWide && m_wideAvailable ? 2 : 1;
            reply(m_offeredCodec == 2 ? "+BCS: 2" : "+BCS: 1");
        }
    }
    else if (line == "AT+CIND=?")
    {
        reply("+CIND: (\"service\",(0,1)),(\"call\",(0,1)),(\"callsetup\",(0-3)),(\"callheld\",(0-2)),"
              "(\"signal\",(0-5)),(\"roam\",(0,1)),(\"battchg\",(0-5))");
        ok();
    }
    else if (line == "AT+CIND?")
    {
        reply("+CIND: 1,0,0,0,5,0,5");
        ok();
    }
    else if (line.rfind("AT+CMER=", 0) == 0)
    {
        ok();
        m_slc = true; // no three-way calling on our side: the SLC is up after CMER
    }
    else if (line == "AT+CHLD=?")
    {
        reply("+CHLD: (0,1,2,3)");
        ok();
    }
    else if (line == "AT+BIND=?")
    {
        reply("+BIND: (1,2)");
        ok();
    }
    else if (line == "AT+BIND?")
    {
        reply("+BIND: 1,1");
        reply("+BIND: 2,1");
        ok();
    }
    else if (line.rfind("AT+XAPL=", 0) == 0)
    {
        reply("+XAPL=iPhone,2");
        ok();
    }
    else if (line == "AT+COPS?")
    {
        reply("+COPS: 0,0,\"PS5\"");
        ok();
    }
    else
    {
        ok(); // everything else (BIA, NREC, VGS, VGM, CLIP, CCWA, CMEE, XAPL extras...): accepted
    }
}

// Asks the headset's SDP server for the hands-free unit (0x111e) and reads
// the RFCOMM channel out of its protocol list (... 19 00 03 08 <channel>).
int HfpAg::findHandsFreeChannel()
{
    m_sdpOut.reset();
    m_sdpReply.clear();
    if (!m_bt.openChannel(m_sdpOut, 0x0001, [this](std::uint32_t, const std::uint8_t* d, int n) {
            if (n > 0 && n <= 1100 && m_sdpReply.empty() &&
                HfpSdpReply::matches(d, static_cast<std::size_t>(n), m_sdpTransaction)) m_sdpReply.assign(d, d + n);
        }))
    {
        logLine("hfp: sdp channel to the headset failed");
        return 0;
    }
    HfpSdpReply reply;
    int channel = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    unsigned emptyPages = 0;
    for (unsigned transaction = 1; transaction <= 128 && !m_bt.cancelled(); ++transaction)
    {
        std::vector<std::uint8_t> request = {6, 0, static_cast<std::uint8_t>(transaction), 0, 15,
            0x35, 3, 0x19, 0x11, 0x1e, 4, 0, 0x35, 5, 0x0a, 0, 4, 0, 4};
        request.push_back(static_cast<std::uint8_t>(reply.continuation.size()));
        request.insert(request.end(), reply.continuation.begin(), reply.continuation.end());
        request[4] = static_cast<std::uint8_t>(request.size() - 5);
        m_sdpTransaction = transaction;
        m_sdpReply.clear();
        const auto previous = reply.attributes.size();
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count();
        if (left <= 0 || !m_bt.send(m_sdpOut.theirCid, request.data(), static_cast<int>(request.size())) ||
            !m_bt.wait([this] { return !m_sdpReply.empty() || m_sdpOut.closed; }, static_cast<std::uint32_t>(left)) ||
            m_sdpReply.empty() || !reply.append(m_sdpReply, transaction)) break;
        if (reply.continuation.empty())
        {
            channel = reply.channel();
            if (channel && channel != reply.contextualChannel())
                logLine("hfp: SDP RFCOMM channel %d lacks matching ProtocolDescriptorList context; accepting for compatibility", channel);
            break;
        }
        if (m_sdpOut.closed) break; // a final reply remains usable even if its channel closed
        if (reply.attributes.size() == previous) { if (++emptyPages > 4) break; }
        else emptyPages = 0;
    }
    logLine("hfp: bounded SDP answer: %zu bytes, RFCOMM channel %d", reply.attributes.size(), channel);
    m_bt.closeChannel(m_sdpOut);
    return channel;
}

// As the phone does: RFCOMM to the headset's hands-free channel. The headset
// then starts the AT handshake as usual.
bool HfpAg::connectOut()
{
    const int channel = findHandsFreeChannel();
    // The headset may have opened RFCOMM while SDP was being queried. Keep its
    // channel and let its AT handshake finish instead of resetting it.
    if (m_ch.theirCid != 0 && !m_ch.closed)
    {
        return true;
    }
    if (channel <= 0 || channel > 30 || !m_bt.linkUp())
    {
        return false;
    }
    m_ch.reset();
    if (!m_bt.openChannel(m_ch, kRfcommPsm, [this](std::uint32_t, const std::uint8_t* d, int n) { onFrame(d, n); }))
    {
        logLine("hfp: rfcomm channel to the headset failed");
        m_bt.closeChannel(m_ch);
        m_ch.reset();
        discardPending();
        m_initiator = false;
        return false;
    }
    const auto fail = [this] {
        m_bt.closeChannel(m_ch);
        m_ch.reset();
        discardPending();
        m_initiator = false;
        return false;
    };
    m_initiator = true;
    sendFrame(0, kSabm | kPf, true, nullptr, 0);
    if (!m_bt.wait([this] { return m_ua[0]; }, 5000))
    {
        logLine("hfp: no UA for dlci 0");
        return fail();
    }
    m_dlci = static_cast<std::uint8_t>(channel << 1); // the initiator's direction bit is 0
    const std::uint8_t pn[8] = {m_dlci, 0xf0, 7, 0, 0x4a, 0x01, 0, 7}; // credit flow, mtu 330, 7 credits
    sendMcc(kPn, true, pn, 8);
    if (!m_bt.wait([this] { return m_pnDone; }, 5000))
    {
        logLine("hfp: no PN answer");
        return fail();
    }
    sendFrame(m_dlci, kSabm | kPf, true, nullptr, 0);
    if (!m_bt.wait([this] { return m_ua[m_dlci]; }, 5000))
    {
        logLine("hfp: no UA for dlci %u", m_dlci);
        return fail();
    }
    m_dlciOpen = true;
    const std::uint8_t msc[2] = {static_cast<std::uint8_t>((m_dlci << 2) | 2 | 1), 0x8d};
    sendMcc(kMsc, true, msc, 2);
    logLine("hfp: rfcomm open to channel %d (dlci %u)", channel, m_dlci);
    return true;
}


bool HfpAg::connect()
{
    if (m_bt.cancelled()) return false;
    // a headset that dialled in opens RFCOMM itself; one we called waits for us
    if (!m_outAttempted &&
        !m_bt.wait([this] { return slcUp() || (m_ch.theirCid != 0 && !m_ch.closed); }, 4000) && m_bt.linkUp())
    {
        m_outAttempted = true;
        connectOut();
    }
    if (m_ch.theirCid != 0 && !m_ch.closed)
    {
        m_bt.wait([this] { return slcUp(); }, 10000);
    }
    logLine("hfp: service level connection %s, headset features %#x, codecs %s", slcUp() ? "up" : "not up",
            m_hfFeatures, m_codecs.c_str());
    return slcUp();
}

int HfpAg::openAudio(bool allowWide, const std::function<bool()>& beforeSco)
{
    if (m_bt.cancelled() || !slcUp())
    {
        return 0;
    }
    reply("+VGS: 12");
    reply("+VGM: 8"); // the AirPods distort at 15
    m_allowWide = allowWide;
    if (m_codecDirty) { m_codec = m_offeredCodec = 0; m_codecDirty = false; }
    bool wide = allowWide && m_wideAvailable;
    if (wide)
    {
        // Slow headsets (Noise Master Buds 2: 3 s, right after an A2DP suspend) answer late.
        // The link must match what the headset agreed, or one side decodes the other's
        // audio with the wrong codec: wait longer, and with no answer agree CVSD explicitly.
        m_codec = 0;
        m_offeredCodec = 2;
        reply("+BCS: 2");
        m_bt.wait([this] { return m_codec != 0; }, 8000);
        if (m_codec == 0)
        {
            m_offeredCodec = 1;
            reply("+BCS: 1");
            m_bt.wait([this] { return m_codec != 0; }, 3000);
        }
    }
    else if (m_haveBac && m_codec != 1)
    {
        // Narrowband by choice: a headset that negotiates codecs may still be on mSBC.
        m_codec = 0;
        m_offeredCodec = 1;
        reply("+BCS: 1");
        m_bt.wait([this] { return m_codec != 0; }, 3000);
    }
    if ((m_haveBac && m_codec != 1 && m_codec != 2) || !slcUp())
    {
        logLine("hfp: no agreed audio codec or service level connection lost; keeping A2DP");
        return 0;
    }
    wide = m_codec == 2;
    bool negotiated = m_haveBac;
    logLine("hfp: codec agreed %d (%s)", wide ? 2 : 1, wide ? "mSBC" : "CVSD");
    if (!beforeSco() || !slcUp())
    {
        return 0;
    }
    // A headset may introduce negotiation while route preparation polls.
    if (!negotiated && m_haveBac)
    {
        negotiated = true;
        if (!m_codec)
        {
            m_offeredCodec = m_allowWide && m_wideAvailable ? 2 : 1;
            reply(m_offeredCodec == 2 ? "+BCS: 2" : "+BCS: 1");
        }
    }
    // A changed BAC during route preparation restarts negotiation in this session.
    if (negotiated && m_codec == 0 && m_offeredCodec)
        m_bt.wait([this] { return m_codec != 0; }, 3000);
    negotiated = negotiated || m_haveBac;
    wide = m_codec == 2; // beforeSco may poll and receive a new BAC.
    if (negotiated ? (m_codec != 1 && m_codec != 2) : (m_haveBac || m_codec != 0))
    {
        return 0;
    }
    struct Setting
    {
        std::uint16_t packets;
        std::uint16_t latency;
        std::uint8_t retransmission;
        const char* name;
    };
    // The Linux kernel's chains; the EDR bits mean "not allowed".
    const Setting msbc[] = {{0x0380, 0x000d, 0x02, "T2"}, {0x03c8, 0x0008, 0x02, "T1"}};
    const Setting cvsd[] = {{0x0380, 0x000a, 0x01, "S3"},
                            {0x0380, 0x0007, 0x01, "S2"},
                            {0x03c8, 0x0007, 0x01, "S1"},
                            {0x03c4, 0xffff, 0x01, "D1"}};
    const auto codecReady = [this](int codec, bool requireAgreement) {
        return slcUp() && (requireAgreement ? m_codec == codec : (m_codec == 0 || m_codec == 1));
    };
    const auto tryChain = [this, &codecReady](const Setting* chain, int count, std::uint16_t voice, int codec,
                                              bool requireAgreement) {
        const char* codecName = codec == 2 ? "mSBC" : "CVSD";
        for (int i = 0; i < count && !m_bt.cancelled(); i++)
        {
            if (!codecReady(codec, requireAgreement))
            {
                logLine("hfp: codec agreement or service level connection lost before voice link %s (%s)",
                        chain[i].name, codecName);
                return -1;
            }
            m_codecLocked = true;
            const int status = m_bt.setupSco(chain[i].packets, chain[i].latency, chain[i].retransmission, voice);
            m_codecLocked = false;
            logLine("hfp: voice link %s (%s) -> %d", chain[i].name, codecName, status);
            if (!codecReady(codec, requireAgreement))
            {
                logLine("hfp: codec agreement or service level connection lost during voice link %s (%s)",
                        chain[i].name, codecName);
                if (status == 0 || m_bt.scoHandle() != 0)
                {
                    closeAudio();
                }
                return -1;
            }
            if (status == 0)
            {
                return codec;
            }
            if (m_codecDirty && slcUp() && !m_bt.cancelled())
            {
                m_codecDirty = false;
                m_codec = 0;
                m_offeredCodec = m_allowWide && m_wideAvailable ? 2 : 1;
                reply(m_offeredCodec == 2 ? "+BCS: 2" : "+BCS: 1");
                m_bt.wait([this] { return m_codec != 0; }, 3000);
                return m_codec ? -2 : -1; // restart with the newly agreed transport
            }
        }
        return 0;
    };
    // voice setting: transparent for mSBC; CVSD from 8-bit two's complement samples
    int result = -1;
    for (unsigned renegotiation = 0; renegotiation < 3; ++renegotiation)
    {
        negotiated = negotiated || m_haveBac;
        wide = m_codec == 2;
        result = tryChain(wide ? msbc : cvsd, wide ? 2 : 4, wide ? 0x0063 : 0x0040, wide ? 2 : 1, negotiated);
        if (result != -2) break;
    }
    if (result > 0)
    {
        return result;
    }
    if (result < 0)
    {
        return 0;
    }
    if (wide && slcUp() && !m_bt.cancelled())
    {
        m_allowWide = false; // failed wideband transport: late wide selections get a CVSD re-offer
        m_codec = 0;
        m_offeredCodec = 1;
        reply("+BCS: 1");
        if (m_bt.wait([this] { return m_codec == 1; }, 3000) && codecReady(1, true))
        {
            for (unsigned renegotiation = 0; renegotiation < 3; ++renegotiation)
            {
                const int fallback = tryChain(cvsd, 4, 0x0040, 1, true);
                if (fallback > 0) return fallback;
                if (fallback != -2) break;
            }
        }
    }
    return 0;
}

void HfpAg::closeAudio()
{
    m_bt.dropSco();
    if (m_codecDirty && slcUp())
    {
        m_codecDirty = false;
        m_codec = 0;
        m_offeredCodec = m_allowWide && m_wideAvailable ? 2 : 1;
        reply(m_offeredCodec == 2 ? "+BCS: 2" : "+BCS: 1");
    }
}

namespace
{
constexpr int kPacket = 24;
const std::uint8_t kH2[4] = {0x08, 0x38, 0xc8, 0xf8};

std::int64_t nowUs()
{
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
} // namespace

HfpVoice::HfpVoice(bool wide, std::uint16_t handle) : m_wide(wide), m_handle(handle)
{
    if (wide)
    {
        m_ready = sbc_init_msbc(&m_enc, 0) == 0;
        if (m_ready) m_ready = sbc_init_msbc(&m_dec, 0) == 0;
        if (!m_ready)
        {
            if (m_enc.priv) sbc_finish(&m_enc);
            if (m_dec.priv) sbc_finish(&m_dec);
        }
    }
    rs_init(&m_up, wide ? 3 : 6, 1);   // to 48 kHz
    rs_init(&m_down, 1, wide ? 3 : 6); // from 48 kHz
    m_nextUs = nowUs();
}

HfpVoice::~HfpVoice()
{
    if (m_wide && m_ready)
    {
        sbc_finish(&m_enc);
        sbc_finish(&m_dec);
    }
}

void HfpVoice::receive(const std::uint8_t* bytes, int n, const std::function<void(const std::int16_t*, int)>& mic)
{
    if (!m_ready) return;
    m_in.insert(m_in.end(), bytes, bytes + n);
    // HCI SCO packets: handle (12 bits) and flags, a length byte, the data
    while (m_in.size() >= 3)
    {
        const std::uint16_t h = static_cast<std::uint16_t>(m_in[0] | (m_in[1] << 8));
        const int len = m_in[2];
        if ((h & 0x0fff) != m_handle)
        {
            m_in.erase(m_in.begin()); // not a header: find the next one
            continue;
        }
        if (m_in.size() < static_cast<std::size_t>(3 + len))
        {
            break;
        }
        m_voice.insert(m_voice.end(), m_in.begin() + 3, m_in.begin() + 3 + len);
        m_in.erase(m_in.begin(), m_in.begin() + 3 + len);
    }
    float link[120], up[720];
    std::int16_t pcm[720];
    int got = 0;
    if (m_wide)
    {
        // mSBC frames: the H2 header and the sync byte, then 57 bytes
        while (m_voice.size() >= 60)
        {
            if (!(m_voice[0] == 0x01 && (m_voice[1] & 0x0f) == 0x08 && m_voice[2] == 0xad))
            {
                m_voice.erase(m_voice.begin());
                continue;
            }
            std::int16_t s[120] = {};
            std::size_t written = 0;
            if (sbc_decode(&m_dec, m_voice.data() + 2, 57, s, sizeof s, &written) <= 0)
            {
                std::memset(s, 0, sizeof s);
            }
            m_voice.erase(m_voice.begin(), m_voice.begin() + 60);
            m_frames++;
            for (int i = 0; i < 120; i++)
            {
                link[i] = s[i] / 32768.0f;
            }
            got = rs_process(&m_up, link, 120, up, 720);
            for (int i = 0; i < got; i++)
            {
                pcm[i] = static_cast<std::int16_t>(up[i] > 1 ? 32767 : up[i] < -1 ? -32768 : up[i] * 32767);
            }
            mic(pcm, got);
        }
        return;
    }
    // CVSD: the controller decodes; 8-bit samples
    while (m_voice.size() >= 24)
    {
        for (int i = 0; i < 24; i++)
        {
            link[i] = static_cast<std::int8_t>(m_voice[static_cast<std::size_t>(i)]) / 128.0f;
        }
        m_voice.erase(m_voice.begin(), m_voice.begin() + 24);
        m_frames++;
        got = rs_process(&m_up, link, 24, up, 720);
        for (int i = 0; i < got; i++)
        {
            pcm[i] = static_cast<std::int16_t>(up[i] > 1 ? 32767 : up[i] < -1 ? -32768 : up[i] * 32767);
        }
        mic(pcm, got);
    }
}

void HfpVoice::play(const float* mono, int n)
{
    if (!m_ready) return;
    float out[2048];
    std::int16_t pcm[2048];
    const int volume = prefs_get("headset_volume");
    while (n > 0)
    {
        const int chunk = n < 1024 ? n : 1024;
        const int got = rs_process(&m_down, mono, chunk, out, 2048);
        // The rate filter can overshoot; limit at the link rate before integer conversion.
        audio_limit(&m_playLimiter, out, static_cast<std::size_t>(got), 1, m_wide ? 16000 : 8000);
        for (int i = 0; i < got; i++)
            pcm[i] = static_cast<std::int16_t>(out[i] * 32767);
        headset_volume_apply(&m_volume, pcm, static_cast<std::size_t>(got), 1, volume);
        m_play.insert(m_play.end(), pcm, pcm + got);
        mono += chunk;
        n -= chunk;
    }
    const std::size_t limit = m_wide ? 8000 : 4000; // over half a second behind: stay live
    if (m_play.size() > limit)
    {
        m_play.erase(m_play.begin(), m_play.end() - static_cast<long>(limit / 5));
    }
}

void HfpVoice::packet(std::uint8_t* out)
{
    if (m_wide)
    {
        // code another 7.5 ms frame whenever less than a packet is left
        while (static_cast<int>(m_out.size()) < kPacket)
        {
            std::int16_t s[120] = {};
            const int have = m_play.size() >= 120 ? 120 : 0;
            for (int i = 0; i < have; i++)
            {
                s[i] = m_play[static_cast<std::size_t>(i)];
            }
            m_play.erase(m_play.begin(), m_play.begin() + have);
            std::uint8_t frame[60] = {0x01, kH2[m_seq++ & 3]};
            ssize_t written = 0;
            sbc_encode(&m_enc, s, sizeof s, frame + 2, 57, &written);
            m_out.insert(m_out.end(), frame, frame + 60);
        }
        std::memcpy(out, m_out.data(), kPacket);
        m_out.erase(m_out.begin(), m_out.begin() + kPacket);
        return;
    }
    for (int i = 0; i < kPacket; i++)
    {
        const float v = i < static_cast<int>(m_play.size()) ? m_play[static_cast<std::size_t>(i)] / 32767.0f : 0;
        out[i] = static_cast<std::uint8_t>(static_cast<std::int8_t>(v * 127));
    }
    m_play.erase(m_play.begin(), m_play.begin() + (m_play.size() < kPacket ? static_cast<long>(m_play.size()) : kPacket));
}

void HfpVoice::pump(bool output)
{
    if (!m_ready) return;
    if (!output && m_output)
    {
        m_play.clear();
        // Keep the unfinished encoded frame: the peer still needs its remaining bytes.
    }
    m_output = output;
    // 24 bytes are 3 ms either way (8000 bytes a second)
    // Preserve the 3 ms timeline across poll stalls. Resetting it to now
    // skips owed packets without consuming their PCM, growing playback delay.
    while (nowUs() + 30000 > m_nextUs)
    {
        std::uint8_t pkt[3 + kPacket];
        pkt[0] = static_cast<std::uint8_t>(m_handle);
        pkt[1] = static_cast<std::uint8_t>(m_handle >> 8);
        pkt[2] = kPacket;
        packet(pkt + 3);
        g_iso.write(pkt, sizeof pkt);
        m_nextUs += 3000;
    }
}
