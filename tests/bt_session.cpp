// SPDX-License-Identifier: AGPL-3.0-or-later
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdarg>
#include <sys/ioctl.h>
#include <cstring>
#include <deque>
#include <functional>
#include <initializer_list>
#include <string>
#include <vector>

int fakeUsbIoctl(int, unsigned long, ...);
#define private public
#include "../third_party/bluev/src/core/bluetooth/bt_stack.cpp"
#include "../third_party/bluev/src/core/bluetooth/bt_stack_events.cpp"
#include "../third_party/bluev/src/core/bluetooth/bt_stack_l2cap.cpp"
#include "../third_party/bluev/src/core/bluetooth/bt_stack_link.cpp"
#include "../third_party/bluev/src/core/bluetooth/usb_hci_transport.cpp"
#include "../src/bt/hfp_ag.cpp"
#include "../src/bt/aacp_mic.cpp"
#include "../third_party/bluev/src/core/audio/a2dp_session.cpp"
#define ioctl fakeUsbIoctl
#include "../third_party/bluev/src/platform/ps5/ugen_device.cpp"
#undef ioctl
#undef private

using namespace bluev;
static int logs;
static std::vector<std::string> messages;
static int reopens;
static int probeReads, selectedAlt;
extern "C" int __wrap_open(const char* path, int, ...)
{
    assert(std::strcmp(path, "/dev/fake-bt") == 0);
    return 123;
}
extern "C" int __wrap_close(int fd) { assert(fd == 123); return 0; }
extern "C" FILE* __wrap_fopen(const char* path, const char*)
{
    assert(std::strcmp(path, "/data/bluev/hfp-alt") == 0);
    ++probeReads;
    FILE* file = std::tmpfile(); assert(file);
    std::fputs("2", file); std::rewind(file); return file;
}
static int isoStartError = 0, isoStartFailures = 0, isoStarts = 0, isoStops = 0;
int fakeUsbIoctl(int, unsigned long request, ...)
{
    if (request == USB_SET_ALTINTERFACE)
    {
        va_list args; va_start(args, request);
        selectedAlt = va_arg(args, usb_alt_interface*)->uai_alt_index;
        va_end(args); return 0;
    }
    if (request == USB_FS_INIT) return 0;
    if (request == USB_FS_START)
    {
        ++isoStarts;
        if (isoStartFailures-- > 0) { errno = isoStartError; return -1; }
        return 0;
    }
    if (request == USB_FS_STOP) { ++isoStops; return 0; }
    errno = EBUSY;
    return -1;
}
namespace bluev {
void logLine(const char* format, ...) {
    ++logs; char text[512]; va_list args; va_start(args, format);
    vsnprintf(text, sizeof text, format, args); va_end(args); messages.emplace_back(text);
}
// Link-loss recovery reports through notify as well as the ordinary log.
// Keep the notification in the same captured host log (no console UI).
void notify(const char* format, ...) {
    char text[512]; va_list args; va_start(args, format);
    vsnprintf(text, sizeof text, format, args); va_end(args);
    logLine("%s", text);
}
bool BtStack::start() { ++reopens; return true; }
void BtStack::setScan(int) {}

void BtStack::onInquiryRecord(const std::uint8_t*, std::int32_t, const std::uint8_t*, int) {}
void BtStack::onSyncConnectionComplete(const std::uint8_t*) {}
}
struct Clock : IClock {
    std::uint64_t now = 0;
    std::uint64_t nowMs() override { return now; }
};
struct Transport : IHciTransport {
    bool fatal = false, accept = true, busy = false;
    bool aclOutBusy() const override { return busy; }
    std::vector<unsigned> disconnects;
    std::function<void()> onPump;
    int pumps = 0;
    std::function<void()> event;
    std::vector<std::vector<std::uint8_t>> sent;
    void select(const char*, const HciLayout&) override {}
    bool open() override { return true; }
    void close() override {}
    bool command(std::uint16_t op, const std::uint8_t* p, std::uint8_t) override {
        if (op == 0x0406) disconnects.push_back(getLe16(p));
        return true;
    }
    bool pump(std::uint32_t) override { ++pumps; if (onPump) onPump(); return false; }
    bool failed() const override { return fatal; }
    int nextEvent(std::uint8_t*, int) override {
        if (event) { auto callback = std::move(event); event = {}; callback(); }
        return 0;
    }
    int nextAcl(std::uint8_t*, int) override { return 0; }
    bool sendAcl(const std::uint8_t* data, std::uint32_t n, std::uint32_t timeout) override {
        assert(timeout == 0 || timeout == 1000);
        if (!accept) return false;
        sent.emplace_back(data, data + n);
        return true;
    }
    int detectRoles(std::uint32_t) override { return 1; }
    std::string describe(const char*) override { return {}; }
};
struct Bonds : IBondStore {
    bool hasKey(const BdAddr&, const BdAddr&) override { return false; }
    bool loadKey(const BdAddr&, const BdAddr&, BondKey&) override { return false; }
    bool saveKey(const BdAddr&, const BondKey&) override { return true; }
    void removeKey(const BdAddr&, const BdAddr&) override {}
    std::string loadName(const BdAddr&) override { return {}; }
    void saveName(const BdAddr&, const std::string&) override {}
    std::vector<BondEntry> list(const BdAddr&) override { return {}; }
    void forget(const BdAddr&) override {}
};
struct Usb : IUsbDirectory {
    const char* internalNode() const override { return ""; }
    std::vector<UsbDevice> adapters() override { return {}; }
    bool nodeInfo(const char*, UsbDevice&) override { return false; }
    bool discoverLayout(const char*, HciLayout&) override { return false; }
};
struct Firmware : IFirmwareStore {
    bool read(const std::string&, std::vector<std::uint8_t>&) override { return false; }
    std::string location() const override { return {}; }
};
struct Fixture {
    Clock clock;
    Transport transport;
    Bonds bonds;
    Usb usb;
    Firmware firmware;
    BtStack bt{transport, bonds, usb, firmware, clock};
    Fixture() {
        bt.m_encOn = true;
        bt.m_connDone = true;
        bt.m_handle = 1;
        bt.m_credits = bt.m_creditsMax = 7;
    }
};

static void callbackSends()
{
    Fixture f;
    HfpAg ag(f.bt);
    ag.m_creditFlow = true;
    ag.m_dlci = 1;
    ag.m_ch.theirCid = 0x40;
    // AT response must remain queued until RFCOMM credit arrives.
    f.transport.event = [&] { ag.sendText("OK"); };
    f.bt.poll(0);
    assert(f.transport.pumps == 1 && f.transport.sent.empty());
    assert(ag.m_theirCredits == 0);
    const std::uint8_t credit[] = {7, kUih | kPf, 1, 1, 0};
    ag.onFrame(credit, sizeof credit);
    assert(f.transport.sent.size() == 1 && ag.m_theirCredits == 0);
    assert(f.transport.sent[0][11] == 'O');
    ag.sendText("stale");
    ag.reset();
    assert(ag.m_pendingText.empty());

    // AACP tick callback must not poll or spend unavailable HCI credits.
    AacpMic mic(f.bt, [](const std::int16_t*, int) {});
    f.bt.m_credits = 0;
    f.transport.sent.clear();
    f.transport.event = [&] { const std::uint8_t data[] = {1, 2}; mic.send(data, 2); };
    f.bt.poll(0);
    assert(f.transport.pumps == 2 && f.transport.sent.empty());
    const std::uint8_t completed[] = {1, 1, 0, 1, 0};
    f.bt.onCompletedPackets(completed, 7);
    f.bt.poll(0);
    assert(f.transport.sent.size() == 1);
    assert(f.transport.sent[0][8] == 1 && f.transport.sent[0][9] == 2);
}

static void nestedPollAndFailure()
{
    Fixture f;
    logs = 0;
    f.transport.event = [&] {
        assert(!f.bt.poll(0));
        bool evaluated = false;
        assert(!f.bt.wait([&] { evaluated = true; return true; }, 1));
        assert(!evaluated);
    };
    assert(f.bt.poll(0));
    assert(f.transport.pumps == 1 && logs == 1);
    assert(f.bt.poll(0)); // guard must release on return
    assert(!f.bt.wait([&] { return f.bt.wait([] { return true; }, 1); }, 0));
    assert(logs == 1); // nested wait also logs only once
    f.transport.fatal = true;
    f.bt.m_encOn = true;
    assert(!f.bt.poll(0) && f.bt.linkLost() && !f.bt.m_encOn);
    assert(!f.bt.wait([] { return false; }, 100, false));
}

static unsigned result(const Transport& transport)
{
    const auto& packet = transport.sent.back();
    assert(packet[8] == 3); // L2CAP connection response
    return getLe16(packet.data() + 16);
}
static void security()
{
    Fixture f;
    f.bt.m_encOn = false;
    L2Channel channel{"profile", 0x46};
    int dispatched = 0;
    f.bt.bindInbound(3, channel, [&](std::uint32_t, const std::uint8_t*, int) { ++dispatched; });
    const std::uint8_t request[] = {3, 0, 0x40, 0};
    f.bt.onChannelRequest(7, request);
    assert(result(f.transport) == 1 && channel.theirCid == 0);
    assert(getLe16(f.transport.sent.back().data() + 12) == channel.ourCid); // pairing pending
    f.bt.dispatch(channel.ourCid, nullptr, 0);
    assert(dispatched == 0);
    f.bt.m_encOn = true;
    f.bt.servicePendingChannels();
    assert(channel.theirCid == 0x40); // same early request resumes after encryption
    assert(f.transport.sent[f.transport.sent.size() - 2][9] == 7);
    f.bt.dispatch(channel.ourCid, nullptr, 0);
    assert(dispatched == 1);
    const std::uint8_t off[] = {0, 1, 0, 0};
    f.bt.onEncryptionChange(off);
    f.bt.dispatch(channel.ourCid, nullptr, 0);
    assert(dispatched == 1);
    channel.configured = channel.up = false;
    const std::uint8_t configure[] = {0x46, 0, 0, 0, 0, 0};
    f.bt.onConfigureRequest(8, configure, 4);
    f.bt.onConfigureResponse(configure);
    assert(!channel.configured && !channel.up);
    f.bt.m_authDone = true;
    f.bt.m_authStatus = 5;
    f.bt.onChannelRequest(8, request);
    assert(result(f.transport) == 3);
    assert(!f.bt.openChannel(channel, 3, {})); // outbound cannot bypass security

    Fixture expired;
    expired.bt.m_encOn = false;
    expired.bt.bindInbound(3, channel, {});
    expired.bt.onChannelRequest(9, request);
    expired.clock.now = 60000;
    expired.bt.servicePendingChannels();
    assert(result(expired.transport) == 3);
    Fixture sdp;
    sdp.bt.m_encOn = false; // the SDP exception is about the unencrypted link
    const std::uint8_t sdpRequest[] = {1, 0, 0x41, 0};
    sdp.bt.onChannelRequest(1, sdpRequest);
    assert(sdp.bt.m_sdp.theirCid == 0x41); // SDP allowed before encryption
    const std::uint8_t sdpConfigure[] = {0x50, 0, 0, 0};
    sdp.bt.onConfigureRequest(2, sdpConfigure, sizeof sdpConfigure);
    assert(sdp.bt.m_sdp.configured);
    Fixture failed;
    failed.bt.m_encOn = false;
    failed.bt.bindInbound(3, channel, {});
    failed.bt.onChannelRequest(2, request);
    failed.bt.m_encStatus = 5;
    failed.bt.servicePendingChannels();
    assert(result(failed.transport) == 3);
}

struct Device : IUsbDevice {
    Clock& clock;
    int calls = 0, completion = 0, status = 0, error = EIO, clockStep = 1;
    bool startOk = true, intermittent = false;
    std::array<std::uint8_t, kUsbTransferBytes> bytes{};
    explicit Device(Clock& c) : clock(c) {}
    bool open(const char*, int, int) override { return true; }
    void close() override {}
    bool openTransfer(int, std::uint8_t, std::uint32_t) override { return true; }
    std::uint8_t* buffer(int) override { return bytes.data(); }
    bool start(int, std::uint32_t) override { return startOk; }
    bool stop(int) override { return true; }
    int complete() override {
        clock.now += clockStep;
        assert(++calls < 1000); // old unbounded reap/pump fails rather than hanging
        return intermittent && calls % 2 == 0 ? -1 : completion;
    }
    UsbTransferResult result(int) override { return {status, 0, 0}; }
    bool control(std::uint8_t, const std::uint8_t*, std::uint16_t) override { return true; }
    void wait(std::uint32_t) override { ++clock.now; }
    int lastError() const override { return error; }
};
static void pumpBounds()
{
    Clock clock;
    Device device(clock);
    UsbHciTransport transport(device, clock, "fake");
    assert(transport.open());
    // Endless empty completions used to evade both reap and pump deadlines.
    assert(!transport.pump(2) && clock.now < 1000 && !transport.failed());
    // Also cover the outer deadline: reap returns one empty completion each
    // time, so old pump() spins even though reap() itself terminates.
    device.intermittent = true;
    const auto began = clock.now;
    assert(!transport.pump(2) && clock.now - began < 10 && !transport.failed());
    device.intermittent = false;
    // A callback's zero-timeout send must not reap/wait while USB out is busy.
    transport.m_pending[64] = true;
    const int before = device.calls;
    const std::uint8_t packet[] = {0};
    assert(!transport.sendAcl(packet, sizeof packet, 0) && device.calls == before);
    device.status = 5;
    assert(!transport.pump(100) && !transport.failed());
    clock.now += 2000;
    assert(!transport.pump(100) && transport.failed());
    transport.close();
    assert(transport.open() && !transport.failed());
    device.completion = -2; // device gone, distinct from an empty completion queue
    assert(!transport.pump(1) && transport.failed());
    transport.close();
    assert(transport.open());
    device.completion = -1;
    device.startOk = false;
    assert(!transport.pump(1) && transport.failed());
}
// Round-two regressions: each targets a behavior present before this round.
static void pendingRetryAndEarlyAcl()
{
    Fixture f;
    f.bt.m_encOn = false;
    L2Channel channel{"rfcomm", 0x46};
    f.bt.bindInbound(3, channel, {});
    const std::uint8_t first[] = {3, 0, 0x40, 0}, retry[] = {3, 0, 0x41, 0};
    f.bt.onChannelRequest(1, first);
    f.bt.onChannelRequest(2, retry);
    int pending = 0;
    for (const auto& request : f.bt.m_pendingChannels) pending += request.psm == 3;
    assert(pending == 1);
    f.transport.sent.clear();
    f.bt.m_encOn = true;
    f.bt.servicePendingChannels();
    assert(f.transport.sent.size() == 2 && channel.theirCid == 0x41);
    assert(getLe16(f.transport.sent[0].data() + 12) == 0x46);

    Fixture early;
    early.bt.m_encOn = false;
    early.bt.m_connDone = false;
    early.bt.m_handle = 0;
    early.bt.bindInbound(3, channel, {});
    const std::uint8_t acl[] = {1, 0x20, 12, 0, 8, 0, 1, 0, 2, 7, 4, 0, 3, 0, 0x42, 0};
    early.bt.handleAcl(acl, sizeof acl);
    assert(early.transport.sent.empty()); // never reply using stale/zero HCI handle
    const std::uint8_t connected[11] = {0, 1}; // target address is all zero in fixture
    early.bt.onConnectionComplete(connected);
    early.bt.poll(0);
    assert(!early.transport.sent.empty() && result(early.transport) == 1);
    assert(getLe16(early.transport.sent.back().data()) == 0x2001);
    assert(getLe16(early.transport.sent.back().data() + 12) == channel.ourCid);
    early.transport.fatal = true;
    early.bt.poll(0);
    for (const auto& request : early.bt.m_pendingChannels) assert(request.psm == 0);
}

static void hfpQueuePressure()
{
    Fixture f;
    HfpAg ag(f.bt);
    ag.m_ch.theirCid = 0x40;
    ag.m_creditFlow = true;
    ag.m_dlci = 1;
    ag.m_theirCredits = 1;
    ag.m_received = 3;
    f.bt.addChannel(ag.m_ch, {});
    f.bt.m_credits = 0;
    for (int i = 0; i < 64; ++i) { const std::uint8_t byte = 0; assert(f.bt.queueSend(0x41, &byte, 1)); }
    ag.sendText("OK");
    assert(ag.m_pendingText.size() == 1 && ag.m_theirCredits == 1 && ag.m_received == 3);
    // A standalone grant must also stay owed when the shared queue is full.
    ag.m_received = 4;
    ag.m_theirCredits = 0;
    ag.flushText();
    assert(ag.m_received == 4);
    f.bt.m_outgoing.clear();
    f.bt.m_credits = 7;
    f.bt.poll(0); // no additional peer frame needed for retry
    assert(ag.m_received == 0 && ag.m_pendingText.size() == 1);
    ag.m_theirCredits = 1;
    f.bt.poll(0);
    assert(ag.m_pendingText.empty() && ag.m_theirCredits == 0);
    ag.sendText("stale");
    const std::uint8_t close[] = {0x46, 0, 0x40, 0};
    f.bt.onChannelClose(1, close);
    assert(ag.m_pendingText.empty());
    ag.m_ch.accept(0x42);
    ag.sendText("stale on ACL disconnect");
    const std::uint8_t disconnected[] = {0, 1, 0, 0x13};
    f.bt.onDisconnectionComplete(disconnected);
    assert(ag.m_pendingText.empty() && ag.m_received == 0);
}

static void smallCreditPools()
{
    for (int buffers : {1, 2, 3, 4, 7})
    {
        Fixture f;
        f.bt.m_credits = 0;
        f.bt.m_creditsMax = buffers;
        f.bt.m_ifCount = buffers < 5 ? buffers : 2;
        f.clock.now = 149;
        assert(!f.bt.canSend());
        f.clock.now = 150;
        assert(f.bt.canSend() && f.bt.m_credits > 0);
        const auto assumed = f.bt.m_assumed;
        const std::uint8_t completed[] = {1, 1, 0, 1, 0};
        const auto credits = f.bt.m_credits;
        f.bt.onCompletedPackets(completed, 7);
        assert(f.bt.m_credits == credits && f.bt.m_assumed == assumed); // no double credit
    }
}

static void transientUsbAndOutWake()
{
    Clock clock;
    Device device(clock);
    UsbHciTransport transport(device, clock, "fake");
    assert(transport.open());
    device.completion = -1;
    device.startOk = false;
    for (int error : {EBUSY, EAGAIN, EINTR})
    {
        device.error = error;
        assert(!transport.pump(0) && !transport.failed());
        assert(!transport.sendAcl(device.bytes.data(), 1, 0) && !transport.failed());
    }
    device.startOk = true;
    device.completion = 64;
    transport.m_pending[64] = true;
    const auto start = clock.now;
    assert(transport.pump(100) && clock.now - start < 100); // wake for OUT, no HCI packet
    device.completion = -1;
    device.startOk = false;
    device.error = ENXIO;
    assert(!transport.sendAcl(device.bytes.data(), 1, 0) && transport.failed());
}

static void isoFailureIsNotDeviceFailure()
{
    Fixture acl;
    acl.bt.m_scoHandle = 2;
    const std::uint8_t disconnected[] = {0, 2, 0, 0x13};
    acl.bt.onDisconnectionComplete(disconnected);
    assert(acl.bt.scoHandle() == 0 && acl.bt.linkUp());
    UgenDevice device;
    device.m_isoOpened = true;
    device.m_transfers = kUsbTransfers;
    device.m_isoMps[0] = device.m_isoMps[1] = 24;
    isoStarts = isoStops = 0;
    isoStartFailures = 1;
    isoStartError = EINTR;
    assert(device.isoStart() && isoStarts == 5); // retry transient start, then arm all four reads
    device.isoStop();
    assert(device.m_isoBusy[0] && device.m_isoStopping[0]); // cancellation still owns buffer
    const int starts = isoStarts;
    assert(!device.isoStart() && isoStarts == starts);
    for (int slot = 0; slot < 4; ++slot) device.isoDone(slot);
    isoStartFailures = 3;
    isoStartError = EIO; // even hard ISO endpoint errors must leave ACL available
    assert(!device.isoStart() && !device.m_failed);
    isoStartFailures = 0;
    assert(device.isoStart());
    for (int i = 0; i < 32; ++i)
    {
        device.m_eps[kUsbTransfers].status = 5;
        device.isoDone(0);
    }
    assert(!device.m_failed && device.m_isoFailed && !g_iso.healthy());
}

static void securityBoundaryState()
{
    Fixture f;
    L2Channel channel{"unopened", 0x46};
    int dispatched = 0;
    f.bt.addChannel(channel, [&](std::uint32_t, const std::uint8_t*, int) { ++dispatched; });
    f.bt.m_encOn = true;
    f.bt.dispatch(0x46, nullptr, 0);
    assert(dispatched == 0); // old registrations are not open on the new link
    const std::uint8_t fragment[] = {4, 0, 0x46, 0, 1, 2};
    assert(!f.bt.m_reassembler.feed(0x2001, fragment, sizeof fragment));
    const std::uint8_t encrypted[] = {0, 1, 0, 1};
    f.bt.onEncryptionChange(encrypted);
    const std::uint8_t continuation[] = {3, 4};
    assert(!f.bt.m_reassembler.feed(0x1001, continuation, sizeof continuation));
}

static void aacpCloseDrains()
{
    Fixture f;
    AacpMic mic(f.bt, [](const std::int16_t*, int) {});
    mic.m_open = mic.m_running = true;
    mic.m_ch.theirCid = 0x40;
    f.bt.m_credits = 0;
    f.transport.onPump = [&] { f.clock.now += 10; f.bt.m_credits = 7; mic.m_ch.closed = true; };
    mic.close();
    assert(f.transport.sent.size() == 2); // stop audio and Conversation Awareness restore
    assert(getLe16(f.transport.sent[0].data() + 12) == 0x58);
    assert(f.transport.sent[1][14] == 0x28 && f.transport.sent[1][15] == 1);
}

// A second call must report its own counts, including the silence baseline.
static void aacpRestartCounters()
{
    Fixture f;
    AacpMic mic(f.bt, [](const std::int16_t*, int) {});
    mic.m_open = true;
    mic.start();
    mic.m_frames = 12;
    mic.m_errors = 3;
    mic.m_decodeUs = 240;
    mic.m_framesAtTick = 12;
    mic.m_silent = 4;
    mic.start(); // An already-running start must not erase current statistics.
    assert(mic.frames() == 12 && mic.errors() == 3 && mic.decodeUs() == 20);
    mic.stop();
    mic.start();
    assert(mic.running() && mic.frames() == 0 && mic.errors() == 0);
    assert(mic.m_decodeUs == 0 && mic.decodeUs() == 0);
    assert(mic.m_framesAtTick == 0 && mic.m_silent == 0);
    assert(mic.silentSeconds() == 1);
    mic.m_frames = 1;
    assert(mic.silentSeconds() == 0);
    mic.stop();
    mic.m_open = false; // The fixture has no real channel to close.
}


static void fixedVoiceAlternate()
{
    UgenDevice device;
    probeReads = selectedAlt = 0;
    assert(device.open("fake-bt", kUsbTransfers, 64));
    assert(selectedAlt == 1 && probeReads == 0);
    device.close();
}
static void wave3Stack()
{
    Fixture f;
    L2Channel channel{"hfp", 0x46};
    f.bt.bindInbound(3, channel, {});
    f.bt.m_encOn = false;
    const std::uint8_t old[] = {3, 0, 0x40, 0}, newer[] = {3, 0, 0x41, 0};
    f.bt.onChannelRequest(1, old);
    f.bt.m_encOn = true;
    f.bt.onChannelRequest(2, newer);
    f.bt.servicePendingChannels();
    assert(channel.theirCid == 0x41); // older pending request cannot replace accepted request
    f.bt.m_credits = 0;
    const std::uint8_t byte = 1;
    assert(f.bt.queueSend(channel.theirCid, &byte, 1));
    const std::uint8_t off[] = {0, 1, 0, 0};
    f.bt.onEncryptionChange(off);
    assert(f.bt.m_outgoing.empty());
    assert(!f.bt.queueSend(channel.theirCid, &byte, 1));

    Fixture pressure;
    L2Channel pending{"hfp", 0x46};
    pressure.bt.bindInbound(3, pending, {});
    pressure.bt.m_credits = 0;
    for (int i = 0; i < 64; ++i) assert(pressure.bt.queueSend(0x49, &byte, 1));
    pressure.bt.onChannelRequest(1, old);
    assert(pending.theirCid == 0);
    pressure.bt.m_outgoing.clear();
    pressure.bt.servicePendingChannels();
    assert(pending.theirCid == 0x40 && pressure.bt.m_outgoing.size() == 2);

    f.bt.setCancel([] { return true; });
    const int pumps = f.transport.pumps;
    assert(!f.bt.wait([] { return false; }, 30000, false));
    assert(f.transport.pumps == pumps);

    Fixture identity;
    identity.bt.m_explicitPeer = true;
    identity.bt.m_target = {1, 2, 3, 4, 5, 6};
    identity.bt.m_connDone = false;
    const std::uint8_t foreign[] = {0, 9, 0, 6, 5, 4, 3, 2, 1, 1, 0};
    identity.bt.onConnectionComplete(foreign);
    assert(!identity.bt.m_connDone && identity.transport.disconnects.back() == 9);

    A2dpSession session(f.bt, f.clock);
    session.m_delayReporting = true; session.m_delayReport = 123; session.m_sinkSeid = 7;
    session.reset();
    assert(!session.m_delayReporting && session.delayReport() == -1 && session.m_sinkSeid == 0);
    f.transport.onPump = [&] { f.clock.now += 1000; };
    session.waitForPeerSetup(false);
    assert(f.transport.pumps == pumps); // manual AVDTP wait also cancels before polling
}
static void incomingDuringDisconnect()
{
    Fixture f;
    L2Channel channel{"rfcomm", 0x46};
    f.bt.bindInbound(3, channel, {});
    // Inject the new generation during the post-disconnect poll instead.
    int pumps = 0;
    f.transport.onPump = [&] {
        f.clock.now += 100;
        if (++pumps == 1) { const std::uint8_t closed[] = {0, 1, 0, 0x13}; f.bt.onDisconnectionComplete(closed); }
        else if (pumps == 2)
        {
            const std::uint8_t connected[] = {0, 2, 0, 0, 0, 0, 0, 0, 0, 1, 0};
            f.bt.onConnectionComplete(connected);
            f.bt.m_encOn = true;
            channel.accept(0x41); channel.up = channel.configured = true;
        }
    };
    f.bt.disconnect();
    assert(f.bt.linkUp() && channel.theirCid == 0x41 && channel.up && channel.configured);
}
static void restoreRefusal()
{
    Fixture f;
    AacpMic mic(f.bt, [](const std::int16_t*, int) {});
    mic.m_running = true; mic.m_ch.theirCid = 0x40;
    f.bt.m_credits = 0;
    const std::uint8_t byte = 0;
    for (int i = 0; i < 64; ++i) assert(f.bt.queueSend(0x41, &byte, 1));
    messages.clear(); mic.stop();
    bool refused = false;
    for (const auto& message : messages)
    {
        refused |= message.find("restore refused") != std::string::npos;
        assert(message.find("restored to") == std::string::npos);
    }
    assert(refused);
}

static void busyDiagnostics()
{
    Fixture f;
    f.transport.busy = true; f.transport.accept = false;
    f.bt.m_ifCount = 1; f.bt.m_inflight[0] = 5; f.clock.now = 25;
    const std::uint8_t byte = 0;
    messages.clear();
    assert(!f.bt.send(0x44, &byte, 1, 0));
    assert(messages.size() == 1 && messages.back().find("in-flight=1 credits=7 oldest=20 ms queue=0") != std::string::npos);
    f.bt.send(0x44, &byte, 1, 0); assert(messages.size() == 1);
    f.clock.now = 1025; f.bt.send(0x44, &byte, 1, 0); assert(messages.size() == 2);
    assert(f.bt.m_ifCount == 1 && f.bt.m_credits == 7); // diagnostics do not retire/credit
    f.bt.m_credits = 0;
    const std::uint8_t completed[] = {1, 1, 0, 1, 0};
    f.bt.onCompletedPackets(completed, 7);
    assert(messages.back().find("restored credits 0 -> 1") != std::string::npos);
}
static void trackedRecovery()
{
    Fixture f;
    f.bt.m_lastLinkHandle = 0xabc; f.bt.m_target = f.bt.m_lastLinkPeer = {1, 2, 3, 4, 5, 6};
    f.bt.m_connDone = false;
    bool retired = false;
    f.transport.onPump = [&] {
        f.clock.now += 1000;
        if (!f.transport.disconnects.empty() && !retired)
        {
            const std::uint8_t done[] = {0, 0xbc, 0x0a, 0x13};
            f.bt.onDisconnectionComplete(done); retired = true;
        }
        else if (retired && !f.bt.m_disconnected)
        {
            const std::uint8_t connected[] = {0, 7, 0, 1, 2, 3, 4, 5, 6, 1, 0};
            f.bt.onConnectionComplete(connected);
        }
    };
    std::uint8_t request[13]{};
    assert(f.bt.recoverExistingLink(request));
    assert(f.transport.disconnects.size() == 1 && f.transport.disconnects[0] == 0xabc);
    Fixture reopen;
    reopen.bt.m_connDone = false; reopen.bt.m_external = true;
    reopen.transport.onPump = [&] { reopen.clock.now += 1000; };
    reopens = 0;
    assert(!reopen.bt.recoverExistingLink(request) && reopens == 1);
    assert(reopen.transport.disconnects.empty());
    assert(!messages.empty() && messages.back() == "BlueV: turn the device off and on, then try again");
}

int main()
{
    fixedVoiceAlternate();
    wave3Stack();
    incomingDuringDisconnect();
    restoreRefusal();
    busyDiagnostics();
    trackedRecovery();
    callbackSends();
    nestedPollAndFailure();
    security();
    pumpBounds();
    pendingRetryAndEarlyAcl();
    hfpQueuePressure();
    smallCreditPools();
    transientUsbAndOutWake();
    isoFailureIsNotDeviceFailure();
    aacpCloseDrains();
    aacpRestartCounters();
    securityBoundaryState();
    puts("PASS: callback queues, reentrancy, USB failure/deadline, L2CAP security");
    return 0;
}
