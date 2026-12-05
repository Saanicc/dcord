// SPDX-License-Identifier: AGPL-3.0-or-later
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <deque>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

#include "sbc.h"
static int initCalls = 0, failInit = 0;
static int testMsbcInit(sbc_t*, unsigned long);
#define sbc_init_msbc testMsbcInit
// Exercise the production parsers and packet sizing with inert host ports.
#define private public
#include "../src/bt/hfp_ag.cpp"
#include "../third_party/bluev/src/core/bluetooth/bt_stack_events.cpp"
#include "../third_party/bluev/src/core/bluetooth/bt_stack_controller.cpp"
#include "../third_party/bluev/src/core/bluetooth/bt_stack_sco.cpp"
#include "../third_party/bluev/src/core/audio/a2dp_streamer.cpp"
#include "../third_party/bluev/src/core/audio/a2dp_params.cpp"
#undef private
#include "../third_party/bluev/src/core/audio/pcm_fifo.cpp"
#undef sbc_init_msbc

using namespace bluev;
static int sends, commands, records, logs, closes, disconnects;
static std::uint16_t disconnectedHandle;
static std::function<void()> waitHook;
static FrameHandler sdpHandler;
static int testMsbcInit(sbc_t* codec, unsigned long flags)
{
    if (++initCalls == failInit) return -1;
    return sbc_init_msbc(codec, flags);
}
extern "C" int prefs_get(const char*) { return 100; }

static std::vector<std::uint8_t> lastSend;

struct Transport : IHciTransport
{
    void select(const char*, const HciLayout&) override {}
    bool open() override { return true; }
    void close() override {}
    bool command(std::uint16_t, const std::uint8_t*, std::uint8_t) override { return true; }
    bool pump(std::uint32_t) override { return false; }
    int nextEvent(std::uint8_t*, int) override { return 0; }
    int nextAcl(std::uint8_t*, int) override { return 0; }
    bool sendAcl(const std::uint8_t*, std::uint32_t, std::uint32_t) override { return true; }
    int detectRoles(std::uint32_t) override { return 1; }
    std::string describe(const char*) override { return {}; }
};
struct Bonds : IBondStore
{
    bool hasKey(const BdAddr&, const BdAddr&) override { return false; }
    bool loadKey(const BdAddr&, const BdAddr&, BondKey&) override { return false; }
    bool saveKey(const BdAddr&, const BondKey&) override { return true; }
    void removeKey(const BdAddr&, const BdAddr&) override {}
    std::string loadName(const BdAddr&) override { return {}; }
    void saveName(const BdAddr&, const std::string&) override {}
    std::vector<BondEntry> list(const BdAddr&) override { return {}; }
    void forget(const BdAddr&) override {}
};
struct Usb : IUsbDirectory
{
    const char* internalNode() const override { return ""; }
    std::vector<UsbDevice> adapters() override { return {}; }
    bool nodeInfo(const char*, UsbDevice&) override { return false; }
    bool discoverLayout(const char*, HciLayout&) override { return false; }
};
struct Firmware : IFirmwareStore
{
    bool read(const std::string&, std::vector<std::uint8_t>&) override { return false; }
    std::string location() const override { return {}; }
};
struct Clock : IClock { std::uint64_t nowMs() override { return 0; } };
struct Audio : IAudioSource
{
    int read(float*, std::uint32_t) override { return 0; }
    bool restart() override { return false; }
    long overruns() override { return 0; }
};

namespace bluev
{
BtStack::BtStack(IHciTransport& t, IBondStore& b, IUsbDirectory& u, IFirmwareStore& f, IClock& c)
    : m_transport(t), m_bondStore(b), m_usb(u), m_firmware(f), m_clock(c) {}
bool BtStack::send(std::uint32_t, const std::uint8_t* p, int n, std::uint32_t)
{
    ++sends;
    lastSend.assign(p, p + n);
    return true;
}
bool BtStack::queueSend(std::uint32_t cid, const std::uint8_t* p, int n) { return send(cid, p, n, 0); }
bool BtStack::refuseNestedPoll() { return false; }
void BtStack::flushOutgoing() {}
void BtStack::servicePendingChannels() {}
bool BtStack::hciSync(std::uint16_t op, const std::uint8_t*, std::uint8_t, int)
{
    return m_ccOp == op && m_ccLen > 5 && m_cc[5] == 0;
}
void BtStack::signaling(const std::uint8_t*, int) { ++records; }
void BtStack::dispatch(std::uint32_t, const std::uint8_t*, int) { ++records; }
bool BtStack::wait(const std::function<bool()>& done, std::uint32_t, bool)
{ if (waitHook) waitHook(); return done(); }
bool BtStack::openChannel(L2Channel& ch, std::uint16_t psm, FrameHandler handler, std::uint64_t) { if (psm == 1) sdpHandler = std::move(handler); ch.accept(0x44); return true; }
void BtStack::closeChannel(L2Channel& ch) { ++closes; ch.closed = true; }
void BtStack::sendDisconnect(std::uint16_t h) { ++disconnects; disconnectedHandle = h; }
IsoPort g_iso;

bool BtStack::cmd(std::uint16_t, const std::uint8_t*, std::uint8_t) { ++commands; return true; }
bool BtStack::isTarget(const std::uint8_t* p) const { return std::memcmp(p, m_target.data(), 6) == 0; }
bool BtStack::hasBond(const BdAddr&) { return false; }
void BtStack::setBond(const BdAddr&) {}
void BtStack::clearSecurity() {}
void BtStack::resetCredits() {}
void BtStack::popInFlight() { --m_ifCount; }
bool BtStack::replyIsOurs(std::uint16_t) { return false; }
void BtStack::onInquiryRecord(const std::uint8_t*, std::int32_t, const std::uint8_t*, int) { ++records; }
void logLine(const char*, ...) { ++logs; }
A2dpSession::A2dpSession(BtStack& bt, IClock& clock) : m_bt(bt), m_clock(clock) {}
}

static void mccBounds(BtStack& bt)
{
    HfpAg ag(bt);
    std::uint8_t payload[127] = {};
    for (int n : {-1, 63, 127})
    {
        sends = 0;
        ag.sendMcc(kTest, false, payload, n);
        assert(sends == 0);
    }
    ag.sendMcc(kTest, false, payload, 62);
    assert(sends == 1 && lastSend.size() == 68);
    std::uint8_t mcc[129] = {};
    mcc[0] = (kTest << 2) | 3;
    mcc[1] = (63 << 1) | 1;
    sends = 0;
    ag.onMcc(mcc, 65);
    assert(sends == 1 && lastSend.size() == 7); // oversized TEST command: NSC, never an echo
    mcc[1] = (62 << 1) | 1;
    sends = 0;
    ag.onMcc(mcc, 64);
    assert(sends == 1);
    auto expectNsc = [&] (const std::uint8_t* p, int n) {
        sends = 0;
        ag.onMcc(p, n);
        assert(sends == 1 && lastSend.size() == 7);
        assert(lastSend[3] == (kNsc << 2 | 1) && lastSend[4] == 3 && lastSend[5] == p[0]);
    };
    mcc[0] = 0xfb;
    mcc[1] = (63 << 1) | 1;
    expectNsc(mcc, 65);
    const std::uint8_t extended[] = {0xfb, 0, 1};
    expectNsc(extended, sizeof extended);
    mcc[0] &= ~2; // unsupported responses must not trigger response loops
    sends = 0;
    ag.onMcc(mcc, 65);
    assert(sends == 0);
}

static void rfcommBounds(BtStack& bt)
{
    HfpAg ag(bt);
    const std::uint8_t ua[] = {7, kUa, 3, 0, 0};
    ag.onFrame(ua, 4); // declared payload has no FCS
    assert(!ag.m_ua[1]);
    ag.onFrame(ua, 5);
    assert(ag.m_ua[1]);
    ag.m_ua[1] = false;
    const std::uint8_t longHeader[] = {7, kUa, 0, 0, 0};
    ag.onFrame(longHeader, 4);
    assert(!ag.m_ua[1]);
    ag.onFrame(longHeader, 5);
    assert(ag.m_ua[1]);
    ag.m_ua[1] = false;
    const std::uint8_t longPayload[] = {7, kUa, 0, 1, 0};
    ag.onFrame(longPayload, sizeof longPayload);
    assert(!ag.m_ua[1]);
    ag.m_creditFlow = true;
    const std::uint8_t credit[] = {7, kUih | kPf, 1, 5, 0};
    ag.onFrame(credit, 4);
    assert(ag.m_theirCredits == 0);
    ag.onFrame(credit, 5);
    assert(ag.m_theirCredits == 5);
    const std::uint8_t creditPayload[] = {7, kUih | kPf, 3, 5, 'A', 0};
    ag.onFrame(creditPayload, 5);
    assert(ag.m_theirCredits == 5 && ag.m_line.empty());
    ag.onFrame(creditPayload, sizeof creditPayload);
    assert(ag.m_theirCredits == 10 && ag.m_line == "A");
    ag.m_line.clear();
    ag.m_creditFlow = false;

    std::uint8_t pn[10] = {static_cast<std::uint8_t>((kPn << 2) | 3), 17};
    sends = 0;
    for (int n = 0; n < 10; ++n)
        ag.onMcc(pn, n);
    assert(sends == 0);
    pn[1] = 15; // complete but too short for PN
    ag.onMcc(pn, 9);
    assert(sends == 0);
    pn[1] = 16; // unsupported two-octet MCC length
    ag.onMcc(pn, 10);
    assert(sends == 0);
    pn[1] = 17;
    ag.onMcc(pn, 10);
    assert(sends == 1);
    pn[0] &= ~2; // PN response, with the same length checks
    pn[1] = 17;
    ag.onMcc(pn, 9);
    assert(!ag.m_pnDone);
    ag.onMcc(pn, 10);
    assert(ag.m_pnDone);
    for (unsigned type : {kMsc, kRls, kRpn})
    {
        const std::uint8_t empty[] = {static_cast<std::uint8_t>((type << 2) | 3), 1};
        sends = 0;
        ag.onMcc(empty, sizeof empty);
        assert(sends == 0);
    }

    auto line = [&](const std::string& s) {
        assert(s.size() < 128);
        std::vector<std::uint8_t> frame = {7, kUih, static_cast<std::uint8_t>((s.size() << 1) | 1)};
        frame.insert(frame.end(), s.begin(), s.end());
        frame.push_back(0);
        ag.onFrame(frame.data(), static_cast<int>(frame.size()));
    };
    ag.m_creditFlow = false;
    sends = 0;
    for (int i = 0; i < 20; ++i)
    {
        line(std::string(100, 'X'));
        assert(ag.m_line.size() <= 1024);
    }
    assert(ag.m_lineOverflow);
    line("AT+CMER=1\r");
    assert(!ag.m_slc && sends == 0 && !ag.m_lineOverflow);
    line("AT+CMER=1\r");
    assert(ag.m_slc && sends == 1);
    ag.m_slc = false;
    for (int i = 0; i < 11; ++i) line(std::string(100, 'x'));
    assert(ag.m_lineOverflow);
    line("at+cmer = 1\n");
    assert(!ag.m_slc && !ag.m_lineOverflow);
    line("at+cmer = 1\n");
    assert(ag.m_slc);
    ag.m_lineOverflow = true;
    ag.reset();
    assert(!ag.m_lineOverflow && ag.m_line.empty());
}

static void eventBounds(BtStack& bt)
{
    struct Event { std::uint8_t code; int minimum; };
    const Event events[] = {{1,1}, {2,1}, {3,11}, {4,10}, {5,4}, {6,3}, {8,4},
        {0x0e,3}, {0x0f,4}, {0x13,1}, {0x16,6}, {0x17,6}, {0x18,23},
        {0x22,1}, {0x2c,17}, {0x2d,9}, {0x2f,255}, {0x31,6}, {0x33,10}};
    std::uint8_t byte = 0;
    bt.handleEvent(&byte, 0);
    bt.handleEvent(&byte, 1);
    for (auto event : events)
    {
        for (int len = 0; len < event.minimum; ++len)
        {
            std::vector<std::uint8_t> e(len + 2);
            e[0] = event.code;
            e[1] = static_cast<std::uint8_t>(len);
            logs = commands = records = 0;
            bt.handleEvent(e.data(), static_cast<int>(e.size()));
            assert(logs == 0 && commands == 0 && records == 0);
            assert(!bt.m_inqDone && !bt.m_connDone && !bt.m_authDone && !bt.m_scoDone && bt.m_ccLen == 0);
            // Declared length cannot substitute for received bytes.
            e[1] = static_cast<std::uint8_t>(event.minimum);
            bt.handleEvent(e.data(), static_cast<int>(e.size()));
            assert(logs == 0 && commands == 0 && records == 0);
        }
    }
    for (std::uint8_t code : {0x02, 0x22})
    {
        std::vector<std::uint8_t> e(31);
        e[0] = code;
        e[1] = 29;
        e[2] = 3; // only two complete records
        records = 0;
        bt.handleEvent(e.data(), static_cast<int>(e.size()));
        assert(records == 0);
        e[2] = 2;
        bt.handleEvent(e.data(), static_cast<int>(e.size()));
        assert(records == 2);
    }
    const std::uint8_t completedShort[] = {0x13, 5, 2, 0, 0, 1, 0};
    bt.m_otherCompleted = 0;
    bt.handleEvent(completedShort, sizeof completedShort);
    assert(bt.m_otherCompleted == 0);
    const std::uint8_t completed[] = {0x13, 5, 1, 0, 0, 1, 0};
    bt.handleEvent(completed, sizeof completed);
    assert(bt.m_otherCompleted == 1);
    const std::uint8_t complete[] = {1, 1, 0};
    bt.handleEvent(complete, sizeof complete);
    assert(bt.m_inqDone);
    // A short Role Discovery return cannot be logged as a full reply.
    const std::uint8_t role[] = {0x0e, 4, 1, 9, 8, 0};
    logs = 0;
    bt.handleEvent(role, sizeof role);
    assert(bt.m_ccLen == sizeof role && logs == 1);

    const std::uint8_t nop[] = {0x0e, 3, 1, 0, 0};
    logs = 0;
    bt.handleEvent(nop, sizeof nop);
    assert(bt.m_ccOp == 0 && bt.m_ccLen == sizeof nop && logs == 0);

    bt.m_connDone = true;
    bt.m_connStatus = 0;
    bt.m_handle = 0;
    // Backing bytes make the missing guards fail deterministically without ASan.
    const std::uint8_t auth[] = {0x06, 2, 0, 0, 0};
    logs = 0;
    bt.m_authDone = false;
    bt.handleEvent(auth, 4);
    assert(!bt.m_authDone && logs == 0);
    const std::uint8_t encrypt[] = {0x08, 3, 0, 0, 0, 1};
    bt.m_encOn = false;
    bt.handleEvent(encrypt, 5);
    assert(!bt.m_encOn && logs == 0);
    const std::uint8_t authValid[] = {0x06, 3, 0, 0, 0};
    bt.handleEvent(authValid, sizeof authValid);
    assert(bt.m_authDone);
    const std::uint8_t encryptValid[] = {0x08, 4, 0, 0, 0, 1};
    bt.handleEvent(encryptValid, sizeof encryptValid);
    assert(bt.m_encOn);
    bt.m_connDone = false;
}

static void controllerBounds(BtStack& bt)
{
    std::memset(bt.m_cc, 0x42, sizeof bt.m_cc);
    const std::uint8_t shortReply[] = {0x0e, 4, 1, 5, 0x10, 0};
    bt.handleEvent(shortReply, sizeof shortReply);
    bt.readBufferSize();
    assert(bt.m_aclMtu == 1021 && bt.m_credits == 7 && bt.m_creditsMax == 7);
    const std::uint8_t reply[] = {0x0e, 9, 1, 5, 0x10, 0, 0x00, 0x02, 0, 3, 0};
    bt.handleEvent(reply, sizeof reply);
    bt.readBufferSize();
    assert(bt.m_aclMtu == 512 && bt.m_credits == 3 && bt.m_creditsMax == 3);
}

static void aclBounds(BtStack& bt)
{
    const std::uint8_t header[4] = {};
    bt.m_otherAclLogged = 0;
    logs = records = 0;
    for (int n = -1; n < 4; ++n)
    {
        bt.handleAcl(header, n);
        assert(logs == 0 && records == 0 && bt.m_otherAclLogged == 0);
    }
    const std::uint8_t shortHeader[2] = {};
    bt.handleAcl(shortHeader, sizeof shortHeader);
    assert(logs == 0 && records == 0);
    const std::uint8_t packet[] = {0, 0x20, 4, 0, 0, 0, 2, 0};
    bt.handleAcl(packet, 7);
    assert(records == 0);
    bt.handleAcl(packet, sizeof packet);
    assert(records == 0 && bt.m_earlyAcl.size() == 1); // hold ACL until Connection Complete
    bt.m_connDone = true;
    bt.m_handle = 0;
    bt.m_earlyAcl.clear();
    bt.handleAcl(packet, sizeof packet);
    assert(records == 1);
}

static void mediaBounds(BtStack& bt, Clock& clock)
{
    A2dpConfig config;
    const std::uint32_t caps = 0x1511;
    assert(chooseA2dpParams(caps | (2u << 16) | (255u << 24), kQualityHigh, config));
    assert(config.poolMin == 2 && config.poolMax == 250 && config.bitpool == 53);
    assert(!chooseA2dpParams(caps | (251u << 16) | (255u << 24), kQualityHigh, config));
    assert(!chooseA2dpParams(caps | (50u << 16) | (40u << 24), kQualityHigh, config));
    assert(!chooseA2dpParams(caps | (1u << 24), kQualityHigh, config));
    assert(chooseA2dpParams(caps | (40u << 24), kQualityNormal, config));
    assert(config.poolMin == 2 && config.bitpool == 40);
    assert(chooseA2dpParams(0x1912 | (2u << 16) | (255u << 24), kQualityHigh, config));
    assert(config.poolMax == 128);

    A2dpSession session(bt, clock);
    Audio audio;
    StreamObserver observer;
    for (unsigned acl : {0u, 1u, 4u, 1021u, 2000u, 65535u})
    {
        bt.m_aclMtu = acl;
        assert(bt.maxFrame() >= 0 && bt.maxFrame() <= 1092);
        if (acl == 1021)
            assert(bt.maxFrame() == 1017);
        for (unsigned mtu : {0u, 20u, 672u, 65535u, 0xffffffffu})
        {
            session.m_media.theirMtu = mtu;
            assert(chooseA2dpParams(caps | (2u << 16) | (250u << 24), kQualityHigh, session.m_config));
            for (unsigned pool : {2u, 53u, 128u, 250u})
            {
                session.m_config.bitpool = pool;
                StreamRun run(bt, session, audio, clock, observer, false);
                if (run.prepareEncoder())
                {
                    const auto bytes = kMediaHeaderBytes + run.m_framesPerPacket * run.m_framelen;
                    assert(run.m_framesPerPacket >= 1 && run.m_framesPerPacket <= 8);
                    assert(bytes <= sizeof run.m_pkt && bytes <= mtu);
                    assert(bytes <= static_cast<unsigned>(bt.maxFrame() - 4));
                }
                else
                {
                    assert(bt.maxFrame() - 4 < kMediaHeaderBytes + static_cast<int>(run.m_framelen) ||
                           mtu < kMediaHeaderBytes + run.m_framelen);
                }
            }
        }
    }
}


static void codecAndDlci(BtStack& bt)
{
    HfpAg unsolicited(bt);
    unsolicited.onAt("at+bcs = 2");
    assert(unsolicited.m_haveBac && unsolicited.m_codec == 2 && unsolicited.m_offeredCodec == 2);
    HfpAg ag(bt);
    ag.onAt("AT+BAC=12,20");
    assert(!ag.m_wideAvailable);
    ag.onAt("AT+BAC=1,2,127,255,128,129,130,256"); // AirPods Pro, console 2026-12-03
    assert(ag.m_wideAvailable && std::string(lastSend.begin(), lastSend.end()).find("ERROR") == std::string::npos);
    ag.onAt("AT+BAC=1,02");
    assert(ag.m_wideAvailable && ag.m_codec == 0);
    ag.m_offeredCodec = 1;
    ag.onAt("at+bCs = 2 "); // late wideband response after a fallback offer
    assert(ag.m_codec == 2 && ag.m_offeredCodec == 2);
    ag.onAt("AT+BCS= 2 "); // harmless duplicate
    assert(ag.m_codec == 2);
    ag.onAt("AT+BCS=1junk");
    assert(ag.m_codec == 2);
    ag.onAt("AT+BCS=1");
    assert(ag.m_codec == 1);
    ag.onAt("AT+BAC=256, 2, 1,2");
    assert(ag.m_codec == 1 && ag.m_offeredCodec == 1); // same supported set
    ag.onAt("AT+BAC=1");
    assert(ag.m_codec == 0 && ag.m_offeredCodec == 1); // changed set renegotiates
    ag.m_codec = ag.m_offeredCodec = 0;
    // Unusual lists are accepted (never ERROR): CVSD always, mSBC only when listed.
    for (const char* odd : {"", "1,", "1,junk", "0", "1,,2", "1, 2", " 2 ", "99999,2"}) {
        ag.onAt(std::string("AT+BAC=") + odd);
        assert(std::string(lastSend.begin(), lastSend.end()).find("ERROR") == std::string::npos);
        assert(ag.m_codec == 0 && ag.m_offeredCodec == 0);
        const std::string list = odd;
        assert(ag.m_wideAvailable == (list.find('2') != std::string::npos && list != "1,junk"));
    }
    ag.onAt("AT+BAC=1");
    assert(ag.m_codec == 0 && ag.m_offeredCodec == 0);
    ag.m_line = "AT+BC";
    ag.m_lineOverflow = ag.m_slc = ag.m_dlciOpen = true;
    ag.m_dlci = 1;
    const std::uint8_t disc[] = {7, kDisc, 1, 0};
    ag.onFrame(disc, sizeof disc);
    assert(ag.m_line.empty() && !ag.m_lineOverflow && !ag.m_slc && !ag.m_dlciOpen);
    assert(ag.m_codecs.empty() && !ag.m_creditFlow);
    ag.m_dlci = 1; ag.m_dlciOpen = true;
    const std::string command = " aT+cMeR = 3 , 0 , 0 , 1\n";
    std::vector<std::uint8_t> frame{7, kUih, static_cast<std::uint8_t>((command.size() << 1) | 1)};
    frame.insert(frame.end(), command.begin(), command.end()); frame.push_back(0);
    ag.onFrame(frame.data(), static_cast<int>(frame.size()));
    assert(ag.m_slc && ag.m_line.empty());
    ag.onAt("at+bac = 1 , 2 , 256");
    assert(ag.m_wideAvailable && ag.m_codecs == " 1 , 2 , 256");
    ag.onAt("AT+BAC=1"); ag.onAt("AT+BCS=1");
    ag.onAt("AT+BAC=");
    assert(ag.m_haveBac && ag.m_codec == 1); // empty equivalent set keeps the agreement
    ag.onAt("AT+XAPL=MiXeD text , \"Case\" ");
}

static void voiceSafety()
{
    for (int fail : {1, 2})
    {
        initCalls = 0; failInit = fail;
        HfpVoice voice(true, 1);
        assert(!voice.ready());
        voice.pump(); // failed initialization never encodes
    }
    failInit = 0;
    HfpVoice voice(true, 1);
    assert(voice.ready());
    voice.m_out.assign(36, 0x5a); // one 24-byte packet already sent from 60-byte frame
    const auto deadline = nowUs() - 60000;
    voice.m_nextUs = deadline;
    int packets = 0;
    std::vector<std::uint8_t> bytes;
    g_iso.write = [&](const std::uint8_t* p, int n) {
        ++packets; bytes.insert(bytes.end(), p + 3, p + n); return true;
    };
    voice.pump(false);
    assert(packets >= 30); // Catch up the 60 ms stall plus the 30 ms lead.
    assert(voice.m_nextUs == deadline + packets * 3000LL);
    assert(bytes.size() >= 36 && std::all_of(bytes.begin(), bytes.begin() + 36,
                                           [](auto b) { return b == 0x5a; }));
    HfpVoice cvsd(false, 1);
    cvsd.m_play.assign(720, 1200); // 90 ms at 8 kHz, including the 60 ms stall.
    const auto cvsdDeadline = nowUs() - 60000;
    cvsd.m_nextUs = cvsdDeadline;
    packets = 0;
    cvsd.pump(true);
    assert(packets >= 30 && cvsd.m_play.empty());
    assert(cvsd.m_nextUs == cvsdDeadline + packets * 3000LL);
    g_iso.write = {};
}

static std::vector<std::uint8_t> sdpPdu()
{
    return {7, 0, 1, 0, 10, 0, 7, 0x35, 5, 0x19, 0, 3, 8, 7, 0};
}
static void repeatedSdpBound(BtStack& bt)
{
    HfpAg ag(bt);
    int transactions = 0;
    waitHook = [&] {
        ++transactions;
        assert(transactions <= 128);
        assert(lastSend.size() >= 3 && lastSend[0] == 6);
        // A progressing peer can reuse its continuation token within the work budget.
        ag.m_sdpReply = {7, 0, lastSend[2], 0, 5, 0, 1, 0, 1, 0xaa};
    };
    assert(ag.findHandsFreeChannel() == 0 && transactions == 128);
    waitHook = {};
}
static void sdpProgress(BtStack& bt)
{
    HfpAg ag(bt);
    auto payload = sdpPdu();
    std::vector<std::uint8_t> attributes(payload.begin() + 7, payload.end() - 1);
    int pages = 0;
    waitHook = [&] {
        ++pages;
        const auto transaction = lastSend[2];
        const std::uint8_t stale[] = {7, 0, 0, 0, 3, 0, 0, 0};
        sdpHandler(0, stale, sizeof stale);
        assert(ag.m_sdpReply.empty());
        const std::uint8_t unrelated[] = {5, 0, transaction, 0, 3, 0, 0, 0};
        sdpHandler(0, unrelated, sizeof unrelated);
        assert(ag.m_sdpReply.empty());
        std::vector<std::uint8_t> response{7, 0, transaction, 0, 4, 0, 0, 1, 0xaa};
        if (pages % 2 == 0)
        {
            response = {7, 0, transaction, 0, 5, 0, 1, attributes[(pages / 2) - 1], 1, 0xaa};
            if (pages == 14) { response[4] = 4; response[8] = 0; response.pop_back(); }
        }
        sdpHandler(0, response.data(), static_cast<int>(response.size()));
    };
    assert(ag.findHandsFreeChannel() == 7 && pages == 14); // more than eight, empty pages allowed
    pages = 0;
    waitHook = [&] { ++pages; ag.m_sdpReply = {7, 0, lastSend[2], 0, 4, 0, 0, 1, 0xaa}; };
    assert(ag.findHandsFreeChannel() == 0 && pages == 5); // bounded no-progress budget
    waitHook = {};
}
static void outgoingCleanup(BtStack& bt)
{
    bt.m_connDone = true; bt.m_connStatus = 0; bt.m_disconnected = false;
    for (int timeout : {1, 2, 3})
    {
        HfpAg ag(bt);
        int waits = 0;
        waitHook = [&] {
            if (waits++ == 0) { ag.m_sdpReply = sdpPdu(); return; }
            if (waits > timeout) return;
            ag.m_ua[0] = true;
            if (waits >= 3) ag.m_pnDone = true;
        };
        closes = 0;
        assert(!ag.connectOut());
        assert(closes == 2 && ag.m_ch.theirCid == 0 && !ag.m_initiator);
        assert(!ag.m_ua[0] && !ag.m_pnDone);
    }
    waitHook = {};
}
static void codecFallback(BtStack& bt)
{
    HfpAg ag(bt);
    bt.m_connDone = true; bt.m_connStatus = 0; bt.m_disconnected = false;
    ag.m_ch.up = ag.m_dlciOpen = ag.m_slc = true;
    ag.onAt("AT+BAC=1,2");
    int sco = 0;
    waitHook = [&] {
        if (ag.m_codec == 0) ag.onAt(ag.m_offeredCodec == 2 ? "AT+BCS=2" : "AT+BCS=1");
        else { bt.m_scoDone = true; bt.m_scoStatus = ++sco <= 2 ? 1 : 0; }
    };
    assert(ag.openAudio(true, [] { return true; }) == 1 && sco == 3);
    assert(ag.m_offeredCodec == 1);
    ag.onAt("AT+BAC=1,2");
    sco = 0;
    int agreements = 0;
    // This case tests negotiation before SCO, not the preceding case's
    // two failed wideband transport attempts. Give it its own peer behavior.
    waitHook = [&] {
        if (ag.m_codec == 0)
        {
            assert(!ag.m_codecLocked && sco == 0);
            ++agreements;
            assert(ag.m_offeredCodec == (agreements == 1 ? 2 : 1));
            ag.onAt(ag.m_offeredCodec == 2 ? "AT+BCS=2" : "AT+BCS=1");
        }
        else
        {
            assert(ag.m_codecLocked && ag.m_codec == 1 && agreements == 2);
            ++sco;
            bt.m_scoDone = true; bt.m_scoStatus = 0;
        }
    };
    assert(ag.openAudio(true, [&] {
        assert(agreements == 1 && sco == 0 && ag.m_codec == 2);
        ag.onAt("AT+BAC=1");
        assert(ag.m_codec == 0 && ag.m_offeredCodec == 1);
        return true;
    }) == 1);
    assert(agreements == 2 && sco == 1); // CVSD agreed before the first SCO attempt
    ag.onAt("AT+BAC=1,2");
    bt.m_scoHandle = 0; disconnects = 0; sco = 0;
    waitHook = [&] {
        if (ag.m_codec == 0) ag.onAt("AT+BCS=2");
        else { ++sco; ag.onAt("AT+BAC=1"); bt.m_scoDone = true; bt.m_scoStatus = 0; bt.m_scoHandle = 0x2a; }
    };
    assert(ag.openAudio(true, [] { return true; }) == 2);
    assert(sco == 1 && bt.scoHandle() == 0x2a && disconnects == 0 && ag.m_codecDirty);
    // Equivalent BAC preserves both the live agreement and the renegotiation
    // already deferred by the preceding real change. Do not clear that state.
    ag.onAt("AT+BAC=1,256");
    assert(ag.m_codec == 2 && ag.m_codecDirty && disconnects == 0);
    ag.onAt("AT+BCS=1"); // supported but cannot change live decoder
    assert(ag.m_codec == 2 && ag.m_offeredCodec == 2);
    ag.closeAudio();
    assert(bt.scoHandle() == 0 && disconnects == 1 && disconnectedHandle == 0x2a);
    assert(!ag.m_codecDirty && ag.m_codec == 0 && ag.m_offeredCodec == 1);
    ag.onAt("AT+BAC=1,2");
    bt.m_scoHandle = 0; sco = 0;
    waitHook = [&] {
        if (!ag.m_codec) ag.onAt(ag.m_offeredCodec == 2 ? "AT+BCS=2" : "AT+BCS=1");
        else
        {
            ++sco;
            if (sco == 1) ag.onAt("AT+BAC=1");
            bt.m_scoDone = true; bt.m_scoStatus = sco == 1 ? 1 : 0;
        }
    };
    assert(ag.openAudio(true, [] { return true; }) == 1 && sco == 2);
    // RFCOMM disconnect during setupSco that succeeds must drop SCO and return 0.
    ag.onAt("AT+BAC=1,2");
    bt.m_scoHandle = 0; disconnects = 0; disconnectedHandle = 0; sco = 0;
    waitHook = [&] {
        if (ag.m_codec == 0) ag.onAt("AT+BCS=2");
        else { ++sco; ag.discardPending(); bt.m_scoDone = true; bt.m_scoStatus = 0; bt.m_scoHandle = 0x2c; }
    };
    assert(ag.openAudio(true, [] { return true; }) == 0);
    assert(sco == 1 && bt.scoHandle() == 0 && disconnects == 1 && disconnectedHandle == 0x2c);
    // Legacy setup stays on CVSD when its first BAC arrives during setupSco.
    ag.m_ch.up = ag.m_dlciOpen = ag.m_slc = true;
    bt.m_scoHandle = 0; disconnects = 0; disconnectedHandle = 0; sco = 0;
    waitHook = [&] { ++sco; ag.onAt("AT+BAC=1"); bt.m_scoDone = true; bt.m_scoStatus = 0; bt.m_scoHandle = 0x2d; };
    assert(ag.openAudio(true, [] { return true; }) == 1);
    assert(sco == 1 && bt.scoHandle() == 0x2d && disconnects == 0);
    bt.m_scoHandle = 0;
    waitHook = {};
}

static void reviewedCodecRecovery(BtStack& bt)
{
    bt.m_connDone = true; bt.m_connStatus = 0; bt.m_disconnected = false; bt.m_scoHandle = 0;
    {
        // P1-4: codec negotiation begins during a failed legacy CVSD attempt.
        HfpAg ag(bt); ag.m_ch.up = ag.m_dlciOpen = ag.m_slc = true;
        unsigned sco = 0, agreements = 0;
        waitHook = [&] {
            if (!ag.m_codecLocked)
            {
                assert(ag.m_haveBac && ag.m_offeredCodec == 2 && ag.m_codec == 0);
                ++agreements; ag.onAt("AT+BCS=2");
            }
            else
            {
                ++sco;
                if (sco == 1) { assert(ag.m_codec == 0); ag.onAt("AT+BAC=1,2"); }
                else assert(ag.m_codec == 2);
                bt.m_scoDone = true; bt.m_scoStatus = sco == 1 ? 1 : 0;
            }
        };
        assert(ag.openAudio(true, [] { return true; }) == 2 && sco == 2 && agreements == 1);
    }
    {
        // P2-1: a changed BAC during failing CVSD fallback must restart its chain.
        HfpAg ag(bt); ag.m_ch.up = ag.m_dlciOpen = ag.m_slc = true;
        ag.onAt("AT+BAC=1,2");
        unsigned sco = 0, agreements = 0;
        waitHook = [&] {
            if (!ag.m_codecLocked)
            {
                ++agreements;
                ag.onAt(ag.m_offeredCodec == 2 ? "AT+BCS=2" : "AT+BCS=1");
            }
            else
            {
                ++sco;
                if (sco == 3) { assert(ag.m_codec == 1); ag.onAt("AT+BAC=1"); }
                bt.m_scoDone = true; bt.m_scoStatus = sco < 4 ? 1 : 0;
            }
        };
        assert(ag.openAudio(true, [] { return true; }) == 1 && sco == 4 && agreements == 3);
    }
    for (bool answerBeforeSco : {false, true})
    {
        // P2-2: an unknown unsolicited BCS must not add a wait after routing changes.
        HfpAg ag(bt); ag.m_ch.up = ag.m_dlciOpen = ag.m_slc = true;
        ag.onAt("AT+BCS=3");
        unsigned sco = 0;
        waitHook = [&] {
            assert(ag.m_codecLocked); // no codec wait in legacy mode
            ++sco; bt.m_scoDone = true; bt.m_scoStatus = 0;
        };
        assert(ag.openAudio(true, [&] {
            if (answerBeforeSco) ag.onAt("AT+BCS=1");
            return true;
        }) == 1 && sco == 1);
    }
    // P3-2: a closed SDP channel terminates the wait even while ACL stays up.
    HfpAg ag(bt);
    unsigned waits = 0;
    waitHook = [&] { ++waits; ag.m_sdpOut.closed = true; };
    assert(ag.findHandsFreeChannel() == 0 && waits == 1 && bt.linkUp());
    waits = 0;
    waitHook = [&] {
        ++waits; ag.m_sdpReply = sdpPdu(); ag.m_sdpOut.closed = true;
    };
    assert(ag.findHandsFreeChannel() == 7 && waits == 1); // final reply wins over same-batch close
    waitHook = {};
    bt.m_scoHandle = 0;
}

static void fifoBounds()
{
    PcmFifo fifo;
    fifo.push(0.5f, -0.5f);
    fifo.pushSilence(std::numeric_limits<int>::min());
    assert(fifo.size() == 1);
    fifo.trimTo(std::numeric_limits<int>::min(), std::numeric_limits<int>::max());
    assert(fifo.size() == 0);
    fifo.pushSilence(std::numeric_limits<int>::max());
    assert(fifo.size() == PcmFifo::kCapacityFrames);
    fifo.trimTo(1, std::numeric_limits<int>::max());
    assert(fifo.size() == 1 && fifo.data()[0] == 0 && fifo.data()[1] == 0);
    fifo.trimTo(std::numeric_limits<int>::max(), -1);
    assert(fifo.size() == 1);
    fifo.push(0.5f, -0.5f);
    fifo.trimTo(1, std::numeric_limits<int>::min());
    assert(fifo.size() == 1 && fifo.data()[0] > 0 && fifo.data()[1] < 0);
}
int main()
{
    Transport transport;
    Bonds bonds;
    Usb usb;
    Firmware firmware;
    Clock clock;
    BtStack bt(transport, bonds, usb, firmware, clock);
    fifoBounds();
    codecAndDlci(bt);
    voiceSafety();
    repeatedSdpBound(bt);
    sdpProgress(bt);
    outgoingCleanup(bt);
    codecFallback(bt);
    reviewedCodecRecovery(bt);
    bt.m_connDone = bt.m_scoDone = false;
    bt.m_handle = 0;
    mccBounds(bt);
    rfcommBounds(bt);
    eventBounds(bt);
    controllerBounds(bt);
    aclBounds(bt);
    mediaBounds(bt, clock);
    puts("PASS: R5-1/R5-2 RFCOMM bounds, R5-3 HCI lengths, R5-4 A2DP packet capacity");
}
