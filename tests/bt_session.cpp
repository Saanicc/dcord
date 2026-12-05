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
#include "../third_party/bluev/src/core/audio/avdtp.cpp"
#include "../third_party/bluev/src/core/audio/a2dp_params.cpp"
#include "../third_party/bluev/src/core/bluetooth/bt_stack_inquiry.cpp"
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
    int saves = 0, removes = 0;
    bool hasKey(const BdAddr&, const BdAddr&) override { return false; }
    bool loadKey(const BdAddr&, const BdAddr&, BondKey&) override { return false; }
    bool saveKey(const BdAddr&, const BondKey&) override { ++saves; return true; }
    void removeKey(const BdAddr&, const BdAddr&) override { ++removes; }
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
    f.bt.onConfigureResponse(configure, sizeof configure);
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
static void completedPeerIdentity()
{
    Fixture f;
    const BdAddr peer{1, 2, 3, 4, 5, 6};
    f.bt.m_target = peer;
    f.bt.m_connDone = false;
    f.bt.m_peerMac = "stale peer";
    const std::uint8_t connected[] = {0, 2, 0, 1, 2, 3, 4, 5, 6, 1, 0};
    f.bt.onConnectionComplete(connected);
    assert(f.bt.linkUp() && f.bt.peerAddress() == addressString(peer));
    f.bt.m_connDone = false;
    auto failed = std::vector<std::uint8_t>(connected, connected + sizeof connected);
    failed[0] = 4;
    f.bt.onConnectionComplete(failed.data());
    assert(!f.bt.linkUp() && f.bt.peerAddress() == addressString(peer));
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

static void discoveryHintsAndBonds()
{
    Fixture f;
    for (unsigned major : {0u, 1u, 2u, 4u, 31u})
    {
        std::uint8_t record[13] = {};
        record[0] = static_cast<std::uint8_t>(major + 1);
        record[9] = static_cast<std::uint8_t>(major);
        f.bt.onInquiryRecord(record, -40, nullptr, 0);
    }
    assert(f.bt.devices().size() == 5);
    auto& device = f.bt.m_devices[0];
    device.name = "TV webos BRAVIA headset"; device.classOfDevice = 0x040c;
    f.bt.m_target = device.address;
    std::uint8_t key[23] = {};
    std::copy(device.address.begin(), device.address.end(), key);
    std::fill(key + 6, key + 22, 0xa5);
    f.bt.onLinkKeyNotification(key);
    assert(f.bonds.saves == 1 && f.bonds.removes == 0 && f.bt.m_key.have);
    key[0] ^= 0x80; // ownership gate unchanged
    f.bt.onLinkKeyNotification(key);
    assert(f.bonds.saves == 1 && f.bonds.removes == 0);
    // P3-1: a dense room must not fill the old 16-entry scan cap before a headset appears.
    for (unsigned i = 0; i < 58; ++i)
    {
        std::uint8_t record[13] = {}; record[0] = static_cast<std::uint8_t>(i); record[1] = 1;
        f.bt.onInquiryRecord(record, -40, nullptr, 0);
    }
    std::uint8_t headset[13] = {}; headset[0] = 0xfe; headset[9] = 4;
    f.bt.onInquiryRecord(headset, -40, nullptr, 0);
    assert(f.bt.devices().size() == 64 && f.bt.devices().back().address[0] == 0xfe);
    headset[0] = 0xff; f.bt.onInquiryRecord(headset, -40, nullptr, 0);
    assert(f.bt.devices().size() == 64); // storage remains bounded
}

static void configurationCounteroffers()
{
    Fixture f;
    L2Channel ch{"counteroffer", 0x46}; ch.psm = 3; ch.accept(0x44);
    f.bt.addChannel(ch, {});
    const std::uint8_t mtu[] = {0x46,0,0,0,1,0,1,2,0x80,0};
    f.bt.onConfigureResponse(mtu, sizeof mtu);
    assert(!ch.up && ch.configRetry && ch.receiveMtu == 128);
    auto oversized = std::vector<std::uint8_t>(mtu, mtu + sizeof mtu);
    oversized[8] = oversized[9] = 0xff;
    f.bt.onConfigureResponse(oversized.data(), oversized.size());
    assert(ch.receiveMtu == L2capReassembler::kMaxPayload);
    const std::uint8_t truncated[] = {0x46,0,0,0,1,0,1,2,0x80};
    ch.receiveMtu = 128; ch.configRetry = false;
    f.bt.onConfigureResponse(truncated, sizeof truncated);
    assert(ch.receiveMtu == 128 && !ch.configRetry);
    const std::uint8_t unknown[] = {0x46,0,0,0,3,0,1,2,0,0};
    f.bt.onConfigureResponse(unknown, sizeof unknown);
    assert(ch.omitMtu && ch.configRetry);
    ch.configRetry = false;
    const std::uint8_t pending[] = {0x46,0,0,0,4,0};
    f.bt.onConfigureResponse(pending, sizeof pending);
    assert(ch.configPending && !ch.up && !ch.configRetry);
    const std::uint8_t continued[] = {0x46,0,1,0,0,0};
    f.bt.onConfigureResponse(continued, sizeof continued);
    assert(!ch.up);
    const std::uint8_t accepted[] = {0x46,0,0,0,0,0};
    f.bt.onConfigureResponse(accepted, sizeof accepted);
    assert(ch.up && !ch.configPending);

    // Exercise actual outgoing retries, not only the parser's state.
    ch.reset(); ch.psm = 3; ch.accept(0x44);
    unsigned requests = 0;
    f.transport.onPump = [&] {
        f.clock.now += 100;
        if (f.transport.sent.empty()) return;
        const auto& packet = f.transport.sent.back();
        if (packet.size() < 16 || packet[8] != 4) return;
        ++requests;
        if (requests == 1)
        {
            assert(getLe16(packet.data() + 18) == 672);
            f.bt.onConfigureResponse(mtu, sizeof mtu);
        }
        else if (requests == 2)
        {
            assert(getLe16(packet.data() + 18) == 128);
            f.bt.onConfigureResponse(unknown, sizeof unknown);
        }
        else
        {
            assert(packet.size() == 16); // rejected option omitted
            f.bt.onConfigureResponse(accepted, sizeof accepted); ch.configured = true;
        }
    };
    assert(f.bt.configureChannel(ch) && requests == 3);
    Fixture waiting;
    L2Channel waitingChannel{"pending", 0x46}; waitingChannel.psm = 3; waitingChannel.accept(0x44);
    waiting.bt.addChannel(waitingChannel, {});
    waiting.transport.onPump = [&] {
        waiting.clock.now += 1000;
        waiting.bt.onConfigureResponse(pending, sizeof pending);
    };
    assert(!waiting.bt.configureChannel(waitingChannel));
    assert(waiting.transport.sent.size() == 1); // no periodic retransmit while pending; deadline retained
}

static void avdtpLifecycle()
{
    Fixture f;
    A2dpSession session(f.bt, f.clock);
    session.m_sig.theirCid = 0x44;
    session.m_peerConfigured = session.m_peerOpened = session.m_peerStarted = true;
    session.m_activeCaps = 0x28281511;
    const auto signal = [&](std::uint8_t code) {
        const std::uint8_t packet[] = {0, code, 4, 7, 0};
        session.onSignal(packet, sizeof packet);
        assert(!f.transport.sent.empty());
        return f.transport.sent.back();
    };
    auto response = signal(avdtp::kGetConfiguration);
    assert(response.size() == 20 && response[8] == 2 && response[9] == 4);
    assert(response[16] == 0x11 && response[17] == 0x15);
    for (int i = 0; i < 2; ++i)
    {
        response = signal(avdtp::kSuspend); // AirPods 0x09
        assert(response[8] == 2 && session.suspended() && !session.m_peerStarted);
    }
    signal(avdtp::kStart);
    assert(!session.suspended() && session.m_peerStarted);
    response = signal(avdtp::kReconfigure);
    assert(response[8] == 3 && response[10] == 7 && response[11] == 0x29);
    response = signal(avdtp::kSecurityControl);
    assert(response[8] == 3 && response[10] == 0x27);
    for (auto code : {avdtp::kClose, avdtp::kClose, avdtp::kAbort, avdtp::kAbort})
    {
        response = signal(code);
        assert(response[8] == 2 && !session.m_peerOpened && !session.m_peerStarted &&
            !session.m_peerConfigured && session.m_media.closed && !session.m_sig.closed && f.bt.linkUp());
    }
    response = signal(avdtp::kGetConfiguration);
    assert(response[8] == 3 && response[10] == 0x31);
    signal(avdtp::kOpen);
    assert(session.m_peerOpened);
    f.bt.m_ifCount = 0; f.bt.m_credits = 7;
    bool resumed = false;
    f.transport.onPump = [&] {
        f.clock.now += 100;
        if (resumed) return;
        resumed = true;
        const std::uint8_t configure[] = {0,3,4,8,1,0,7,6,0,0,0x11,0x15,40,40};
        session.onSignal(configure, sizeof configure);
        const std::uint8_t open[] = {0,6,4}, start[] = {0,7,4};
        session.onSignal(open, sizeof open);
        session.m_media.accept(0x45); session.m_media.up = session.m_media.configured = true;
        session.onSignal(start, sizeof start);
    };
    assert(session.peerReleased() && session.resumeAfterPeerClose());
    assert(resumed && !session.peerReleased() && !session.suspended() && f.bt.linkUp());
    assert(session.config().freqMode == 0x11 && session.config().bitpool == 40);
    assert(f.transport.disconnects.empty());
}

static void avdtpConfigurationFallback()
{
    for (int scenario : {0, 1, 2})
    {
        Fixture f;
        A2dpSession session(f.bt, f.clock);
        session.m_sig.theirCid = 0x44;
        session.m_sinkSeid = 2;
        session.m_delayReporting = true;
        unsigned configurations = 0;
        std::vector<std::uint8_t> first;
        f.transport.onPump = [&] {
            f.clock.now += 100;
            assert(!f.transport.sent.empty());
            const auto& packet = f.transport.sent.back();
            assert(packet.size() >= 10 && packet[9] == avdtp::kSetConfiguration);
            ++configurations;
            if (configurations == 1) { first = packet; assert(packet.size() == 24); }
            else if (configurations == 2)
            {
                assert(packet.size() == 22);
                assert(std::equal(first.begin() + 10, first.begin() + 22, packet.begin() + 10));
            }
            const bool accept = scenario == 0 ? configurations == 2 : scenario == 1 ? configurations == 3 : false;
            const std::uint8_t response[] = {static_cast<std::uint8_t>((session.m_label << 4) | (accept ? 2 : 3)),
                avdtp::kSetConfiguration, 7, 0x29};
            session.onSignal(response, sizeof response);
            // Model the controller retiring each command's ACL packet.
            f.bt.m_ifCount = 0; f.bt.m_credits = 7;
        };
        const bool configured = session.configureSink(0x3502ffff, 120000);
        assert(configured == (scenario != 2));
        assert(configurations <= 9 && configurations >= 2); // 8 choices + one retry without delay reporting
        if (configured) assert(!session.m_delayReporting && session.m_peerConfigured);
    }
}

static void avdtpEndpointFallback()
{
    Fixture f;
    A2dpSession session(f.bt, f.clock);
    session.m_sig.theirCid = 0x44;
    session.m_media.accept(0x45);
    session.m_media.up = session.m_media.configured = true;
    unsigned rejected = 0, accepted = 0, discoveries = 0;
    std::size_t processed = 0;
    f.transport.onPump = [&] {
        f.clock.now += 100;
        if (processed == f.transport.sent.size()) return;
        const auto packet = f.transport.sent[processed++];
        assert(packet.size() >= 10);
        const auto code = packet[9];
        std::vector<std::uint8_t> response{static_cast<std::uint8_t>((session.m_label << 4) | 2), code};
        if (code == avdtp::kDiscover)
        {
            ++discoveries;
            response.insert(response.end(), {8,8,12,8}); // sink SEIDs 2 and 3
        }
        else if (code == avdtp::kGetAllCapabilities || code == avdtp::kGetCapabilities)
            response.insert(response.end(), {1,0,7,6,0,0,0x11,0x15,2,2,8,0});
        else if (code == avdtp::kSetConfiguration)
        {
            if (packet[10] == 8)
            {
                ++rejected; response[0] |= 1; response.insert(response.end(), {7,0x29});
            }
            else { assert(packet[10] == 12); ++accepted; }
        }
        else assert(code == avdtp::kOpen || code == avdtp::kStart);
        session.onSignal(response.data(), static_cast<int>(response.size()));
        f.bt.m_ifCount = 0; f.bt.m_credits = 7;
    };
    assert(session.driveSetup());
    assert(session.m_sinkSeid == 3 && rejected == 2 && accepted == 1 && discoveries == 2);
}

static void retiredChannelDisconnects()
{
    Fixture f;
    L2Channel media{"media", 0x42}; media.psm = 0x19; media.accept(0x50);
    f.bt.addChannel(media, {});
    media.configRetry = media.configPending = true;
    f.bt.retireChannel(media);
    assert(media.closed && !media.configRetry && !media.configPending);
    media.reset(); media.psm = 0x19; media.accept(0x51);
    media.up = media.configured = true;
    unsigned closed = 0;
    media.onClosed = [&] { ++closed; };
    f.bt.m_outgoing.push_back({0x51, {0x55}});
    const std::uint8_t staleResponse[] = {7,1,4,0,0x50,0,0x42,0};
    f.bt.signaling(staleResponse, sizeof staleResponse);
    const std::uint8_t staleRequest[] = {0x42,0,0x50,0};
    const auto sent = f.transport.sent.size();
    f.bt.onChannelClose(2, staleRequest);
    assert(f.transport.sent.size() == sent + 1); // always acknowledge the old request
    assert(!media.closed && closed == 0 && f.bt.m_outgoing.size() == 1);
    const std::uint8_t currentRequest[] = {0x42,0,0x51,0};
    f.bt.onChannelClose(3, currentRequest);
    assert(media.closed && closed == 1 && f.bt.m_outgoing.empty());
    media.closed = false;
    const std::uint8_t currentResponse[] = {7,4,4,0,0x51,0,0x42,0};
    f.bt.signaling(currentResponse, sizeof currentResponse);
    assert(media.closed);
}

static void outgoingChannelStateReset()
{
    Fixture f;
    L2Channel media{"media", 0x42}; media.psm = 0x19; media.accept(0x50);
    media.closed = media.up = media.configured = true;
    media.configAttempts = 6; media.receiveMtu = 48;
    media.omitMtu = media.configRetry = media.configPending = true;
    unsigned connects = 0, configurations = 0;
    f.transport.onPump = [&] {
        f.clock.now += 100;
        const auto packet = f.transport.sent.back();
        assert(packet.size() >= 12);
        if (packet[8] == 2)
        {
            ++connects;
            assert(!media.closed && !media.up && !media.configured && media.theirCid == 0);
            assert(media.configAttempts == 0 && media.receiveMtu == 672 && !media.omitMtu &&
                !media.configRetry && !media.configPending);
            const std::uint8_t response[] = {0x51,0,0x42,0,0,0,0,0};
            f.bt.onChannelResponse(response);
        }
        else
        {
            assert(packet[8] == 4 && packet.size() == 20 && getLe16(packet.data() + 18) == 672);
            ++configurations;
            const std::uint8_t response[] = {0x42,0,0,0,0,0};
            f.bt.onConfigureResponse(response, sizeof response); media.configured = true;
        }
    };
    assert(f.bt.openChannel(media, 0x19, {}));
    assert(connects == 1 && configurations == 1 && media.theirCid == 0x51 && !media.closed && media.up);
}

static void configureResponseGuards()
{
    Fixture f;
    L2Channel ch{"counteroffer", 0x46}; ch.psm = 3; ch.accept(0x44);
    f.bt.addChannel(ch, {});
    const std::uint8_t continued[] = {0x46,0,1,0,1,0,1,2,0x80,0};
    f.bt.onConfigureResponse(continued, sizeof continued);
    assert(ch.configPending && !ch.configRetry && ch.receiveMtu == 128);
    f.bt.servicePendingChannels(); assert(f.transport.sent.empty());
    const std::uint8_t final[] = {0x46,0,0,0,1,0};
    f.bt.onConfigureResponse(final, sizeof final);
    f.bt.servicePendingChannels(); assert(f.transport.sent.size() == 1);
    ch.configRetry = false; ch.closed = true;
    f.bt.onConfigureResponse(final, sizeof final);
    assert(!ch.configRetry);
    ch.closed = false; ch.up = true;
    f.bt.onConfigureResponse(final, sizeof final); assert(!ch.configRetry);
    ch.up = false; ch.theirCid = 0;
    f.bt.onConfigureResponse(final, sizeof final); assert(!ch.configRetry);
    ch.configRetry = true;
    f.bt.servicePendingChannels(); assert(f.transport.sent.size() == 1);
}

static void avdtpFallbackPriorityAndDeadline()
{
    Fixture f;
    A2dpSession session(f.bt, f.clock); session.m_sig.theirCid = 0x44; session.m_sinkSeid = 2;
    std::vector<unsigned> modes, pools;
    f.transport.onPump = [&] {
        f.clock.now += 100;
        const auto packet = f.transport.sent.back();
        assert(packet[9] == avdtp::kSetConfiguration);
        modes.push_back(packet[18]); pools.push_back(packet[20]);
        const std::uint8_t rejected[] = {static_cast<std::uint8_t>((session.m_label << 4) | 3),3,7,0x29};
        session.onSignal(rejected, sizeof rejected);
        f.bt.m_ifCount = 0; f.bt.m_credits = 7;
    };
    assert(!session.configureSink(0x3502ffff, 20000));
    assert(modes == std::vector<unsigned>({0x11,0x21,0x12,0x22,0x11,0x21,0x12,0x22}));
    assert(pools == std::vector<unsigned>({40,40,40,40,2,2,2,2}));
    Fixture timeout;
    A2dpSession silent(timeout.bt, timeout.clock); silent.m_sig.theirCid = 0x44;
    timeout.transport.onPump = [&] { timeout.clock.now += 100; };
    assert(!silent.driveSetup() && timeout.clock.now <= 20000);
    assert(timeout.transport.sent.size() == 2); // timed-out Discover, no next endpoint
    Fixture remaining;
    A2dpSession limited(remaining.bt, remaining.clock); limited.m_sig.theirCid = 0x44;
    remaining.clock.now = 19900;
    remaining.transport.onPump = [&] { remaining.clock.now += 100; };
    assert(limited.command(avdtp::kDiscover, nullptr, 0, 20000) == -1);
    assert(remaining.clock.now == 20000 && remaining.transport.sent.size() == 1);
    Fixture channelBudget;
    L2Channel media{"media", 0x42};
    channelBudget.clock.now = 19900;
    channelBudget.transport.onPump = [&] { channelBudget.clock.now += 100; };
    assert(!channelBudget.bt.openChannel(media, 0x19, {}, 20000));
    assert(channelBudget.clock.now == 20000 && channelBudget.transport.sent.size() == 1);

    Fixture configureTimeout;
    A2dpSession stalled(configureTimeout.bt, configureTimeout.clock); stalled.m_sig.theirCid = 0x44;
    unsigned discoveries = 0;
    std::size_t processed = 0;
    configureTimeout.transport.onPump = [&] {
        configureTimeout.clock.now += 100;
        configureTimeout.bt.m_ifCount = 0; configureTimeout.bt.m_credits = 7;
        if (processed == configureTimeout.transport.sent.size()) return;
        const auto packet = configureTimeout.transport.sent[processed++];
        const auto code = packet[9];
        std::vector<std::uint8_t> response{static_cast<std::uint8_t>((stalled.m_label << 4) | 2),code};
        if (code == avdtp::kDiscover) { ++discoveries; response.insert(response.end(), {8,8,12,8}); }
        else if (code == avdtp::kGetAllCapabilities)
            response.insert(response.end(), {1,0,7,6,0,0,0x11,0x15,2,2});
        else { assert(code == avdtp::kSetConfiguration); return; } // no response
        stalled.onSignal(response.data(), static_cast<int>(response.size()));
    };
    assert(!stalled.driveSetup() && discoveries == 1 && configureTimeout.clock.now <= 20000);
}

static void avdtpResumeInterleavings()
{
    // Refused Start, new Suspend during Start, second Close during the start
    // grace period, and second Abort during the outbound Start transaction.
    for (unsigned scenario : {0u, 1u, 2u, 3u})
    {
        Fixture f;
        A2dpSession session(f.bt, f.clock); session.m_sig.accept(0x44);
        session.m_sig.up = session.m_sig.configured = true;
        const auto signal = [&](std::uint8_t code) {
            const std::uint8_t packet[] = {0,code,4}; session.onSignal(packet, sizeof packet);
        };
        const auto configure = [&] {
            const std::uint8_t packet[] = {0,3,4,8,1,0,7,6,0,0,0x11,0x15,40,40};
            session.onSignal(packet, sizeof packet); signal(avdtp::kOpen);
            session.m_media.accept(0x45); session.m_media.up = session.m_media.configured = true;
        };
        signal(avdtp::kClose); configure();
        assert(session.peerReleased() && !session.suspended());
        unsigned releases = 0, starts = 0, reopened = 0;
        f.transport.onPump = [&] {
            f.clock.now += 100; f.bt.m_ifCount = 0; f.bt.m_credits = 7;
            if (releases)
            {
                assert(session.peerReleased() && session.m_media.closed); // release was not overwritten
                ++reopened; configure(); signal(avdtp::kStart); return;
            }
            if (scenario == 2)
            {
                ++releases; signal(avdtp::kClose); return;
            }
            const auto packet = f.transport.sent.back();
            if (packet[9] != avdtp::kStart || (packet[8] & 3) != avdtp::kCommand) return;
            ++starts;
            if (scenario == 3) { ++releases; signal(avdtp::kAbort); return; }
            if (scenario == 1) signal(avdtp::kSuspend);
            const std::uint8_t response[] = {static_cast<std::uint8_t>((session.m_label << 4) | (scenario == 1 ? 2 : 3)),7};
            session.onSignal(response, sizeof response);
        };
        assert(scenario == 0 ? session.start(false) : session.resumeAfterPeerClose());
        assert(!session.peerReleased() && !session.m_media.closed && f.bt.linkUp());
        assert(session.suspended() == (scenario == 1));
        assert(reopened == (scenario >= 2 ? 1u : 0u));
        assert(starts == (scenario == 2 ? 0u : 1u));
    }
}

static void avdtpDriveReleaseInterleavings()
{
    for (bool duringStart : {false, true})
    {
        Fixture f;
        A2dpSession session(f.bt, f.clock); session.m_sig.theirCid = 0x44;
        session.m_media.accept(0x45); session.m_media.up = session.m_media.configured = true;
        bool opened = false, released = false;
        std::size_t processed = 0;
        f.transport.onPump = [&] {
            f.clock.now += 100; f.bt.m_ifCount = 0; f.bt.m_credits = 7;
            const auto release = [&] {
                const std::uint8_t packet[] = {0,static_cast<std::uint8_t>(duringStart ? avdtp::kAbort : avdtp::kClose),4};
                session.onSignal(packet, sizeof packet); released = true;
            };
            if (opened && !duringStart) { release(); return; }
            if (processed == f.transport.sent.size()) return;
            const auto packet = f.transport.sent[processed++];
            const auto code = packet[9];
            if (code == avdtp::kStart && duringStart) { release(); return; }
            std::vector<std::uint8_t> response{static_cast<std::uint8_t>((session.m_label << 4) | 2),code};
            if (code == avdtp::kDiscover) response.insert(response.end(), {8,8});
            else if (code == avdtp::kGetAllCapabilities)
                response.insert(response.end(), {1,0,7,6,0,0,0x11,0x15,40,40});
            else if (code == avdtp::kOpen) opened = true;
            else assert(code == avdtp::kSetConfiguration);
            session.onSignal(response.data(), static_cast<int>(response.size()));
        };
        assert(!session.driveSetup() && released);
        assert(session.peerReleased() && session.m_media.closed && !session.m_peerConfigured && f.bt.linkUp());
    }
}

static void inboundChannelSurvivesOpen()
{
    for (bool alreadyUp : {false, true})
    {
        Fixture f;
        L2Channel media{"media", 0x42}; media.psm = 0x19; media.accept(0x51);
        media.up = alreadyUp; media.configAttempts = 3; media.receiveMtu = 128; media.omitMtu = true;
        f.bt.addChannel(media, {});
        unsigned polls = 0;
        f.transport.onPump = [&] {
            ++polls; f.clock.now += 100;
            assert(media.theirCid == 0x51 && media.connDone && media.up == alreadyUp);
            if (!alreadyUp)
            {
                const std::uint8_t response[] = {0x42,0,0,0,0,0};
                f.bt.onConfigureResponse(response, sizeof response);
            }
            const std::uint8_t request[] = {0x42,0,0,0};
            f.bt.onConfigureRequest(1, request, sizeof request);
        };
        assert(f.bt.openChannel(media, 0x19, {}));
        assert(polls == 1 && media.theirCid == 0x51 && media.up && media.configured && !media.closed);
        assert(media.configAttempts == (alreadyUp ? 3u : 4u) && media.receiveMtu == 128 && media.omitMtu);
        for (const auto& packet : f.transport.sent) assert(packet[8] != 2); // no outgoing connection collision
        const auto sent = f.transport.sent.size();
        assert(f.bt.openChannel(media, 0x19, {})); // already live: return without a reset or another request
        assert(polls == 1 && f.transport.sent.size() == sent && media.theirCid == 0x51);
    }
}

static void startReleaseDoesNotResume()
{
    Fixture f;
    A2dpSession session(f.bt, f.clock); session.m_sig.accept(0x44);
    session.m_sig.up = session.m_sig.configured = true;
    session.m_peerConfigured = session.m_peerOpened = true; session.m_peerCaps = 0x28281511;
    session.m_media.accept(0x45); session.m_media.up = session.m_media.configured = true;
    unsigned polls = 0;
    f.transport.onPump = [&] {
        assert(++polls == 1); // start must not enter an idle resume wait without the Radio tick
        f.clock.now += 100;
        const std::uint8_t close[] = {0,8,4}; session.onSignal(close, sizeof close);
    };
    assert(!session.start(false) && session.peerReleased() && polls == 1 && f.bt.linkUp());
    const auto began = f.clock.now;
    f.transport.onPump = [&] { f.clock.now += 50; assert(f.clock.now - began <= 20000); };
    assert(!session.resumeAfterPeerClose());
    assert(f.clock.now - began == 20000); // active-session idle resume also has a deadline
}

static void peerConfigurationSupersedesSetup()
{
    // Fresh peer configuration during our Discover, during initial following,
    // and during active-session resume must all lead to the new stream.
    for (unsigned scenario : {0u, 1u, 2u})
    {
        Fixture f;
        A2dpSession session(f.bt, f.clock); session.m_sig.accept(0x44);
        session.m_sig.up = session.m_sig.configured = true;
        if (scenario != 0)
        {
            session.m_peerConfigured = true; session.m_peerCaps = 0x28281511;
            session.m_peerReleased = scenario == 2;
        }
        unsigned configurations = 0;
        f.transport.onPump = [&] {
            f.clock.now += 100; f.bt.m_ifCount = 0; f.bt.m_credits = 7;
            if (scenario == 0 && (f.transport.sent.empty() || f.transport.sent.back()[9] != avdtp::kDiscover)) return;
            assert(++configurations == 1);
            const std::uint8_t configure[] = {0,3,4,8,1,0,7,6,0,0,0x21,0x15,40,40};
            const std::uint8_t open[] = {0,6,4}, start[] = {0,7,4};
            session.onSignal(configure, sizeof configure); session.onSignal(open, sizeof open);
            session.m_media.accept(0x45); session.m_media.up = session.m_media.configured = true;
            session.onSignal(start, sizeof start);
        };
        assert(scenario == 2 ? session.resumeAfterPeerClose() : session.start(false));
        assert(configurations == 1 && session.config().freqMode == 0x21 && !session.peerReleased() && f.bt.linkUp());
    }
    for (bool resume : {false, true})
    {
        Fixture f;
        A2dpSession session(f.bt, f.clock); session.m_sig.accept(0x44);
        session.m_sig.up = session.m_sig.configured = true;
        session.m_peerConfigured = true; session.m_peerCaps = 0x28281511; session.m_peerReleased = resume;
        unsigned configurations = 0;
        f.transport.onPump = [&] {
            f.clock.now += 100; assert(++configurations <= 3);
            const std::uint8_t configure[] = {0,3,4,8,1,0,7,6,0,0,0x21,0x15,40,40};
            session.onSignal(configure, sizeof configure);
        };
        assert(!(resume ? session.resumeAfterPeerClose() : session.start(false)));
        assert(configurations == 3); // repeated reconfiguration cannot create unbounded work
    }
}

static void prepareSuspendedStream(A2dpSession& session)
{
    session.m_sig.accept(0x44);
    session.m_sig.up = session.m_sig.configured = true;
    // Use a peer-selected endpoint distinct from the outgoing-setup endpoint.
    const std::uint8_t configure[] = {0,3,4,12,1,0,7,6,0,0,0x11,0x15,40,40};
    session.onSignal(configure, sizeof configure);
    session.m_media.accept(0x45);
    session.m_media.up = session.m_media.configured = true;
    session.m_peerOpened = session.m_peerStarted = true;
    const std::uint8_t suspend[] = {0,9,4};
    session.onSignal(suspend, sizeof suspend);
    assert(session.suspended() && session.m_remoteSeid == 12);
}

static void suspendSourceResume()
{
    Fixture f;
    A2dpSession session(f.bt, f.clock);
    prepareSuspendedStream(session);
    const auto generation = session.streamGeneration();
    const auto before = f.transport.sent.size();
    assert(!session.resumeIfSuspended(false) && f.transport.sent.size() == before);
    unsigned starts = 0;
    f.transport.onPump = [&] {
        f.clock.now += 10;
        const auto& packet = f.transport.sent.back();
        assert(packet[9] == avdtp::kStart && packet[10] == 12);
        ++starts;
        assert(session.suspended()); // sending Start alone must not clear Suspend
        const std::uint8_t response[] = {static_cast<std::uint8_t>((session.m_label << 4) | 2),7};
        session.onSignal(response, sizeof response);
    };
    assert(session.resumeIfSuspended(true));
    assert(starts == 1 && !session.suspended() && session.m_peerStarted);
    assert(session.streamGeneration() == generation && session.m_media.theirCid == 0x45);
    assert(!session.resumeIfSuspended(true) && starts == 1);
}

static void suspendResumeBackoff()
{
    for (bool unanswered : {false, true})
    {
        Fixture f;
        A2dpSession session(f.bt, f.clock);
        prepareSuspendedStream(session);
        std::size_t processed = f.transport.sent.size();
        unsigned starts = 0;
        f.transport.onPump = [&] {
            f.clock.now += 100;
            f.bt.m_ifCount = 0; f.bt.m_credits = 7;
            if (processed == f.transport.sent.size()) return;
            const auto& packet = f.transport.sent[processed++];
            assert(packet[9] == avdtp::kStart && packet[10] == 12);
            ++starts;
            if (!unanswered)
            {
                const std::uint8_t reject[] = {static_cast<std::uint8_t>((session.m_label << 4) | 3),7,12,0x31};
                session.onSignal(reject, sizeof reject);
            }
        };
        for (unsigned attempt = 1; attempt <= 4; ++attempt)
        {
            const auto began = f.clock.now;
            assert(!session.resumeIfSuspended(true) && session.suspended());
            assert(starts == attempt && f.clock.now - began <= 1000);
            assert(session.m_resumeAttempts == attempt);
            assert(session.m_resumeAt == f.clock.now + (1000u << std::min(attempt - 1, 2u)));
            if (attempt < 4)
            {
                f.clock.now = session.m_resumeAt - 1;
                assert(!session.resumeIfSuspended(true) && starts == attempt);
                ++f.clock.now;
            }
        }
        f.clock.now += 60000;
        const auto sent = f.transport.sent.size();
        assert(!session.resumeIfSuspended(true) && f.transport.sent.size() == sent);
        // A new peer Suspend gets a fresh bounded retry budget.
        const std::uint8_t suspend[] = {0,9,4};
        session.onSignal(suspend, sizeof suspend);
        assert(session.m_resumeAttempts == 0);
        processed = f.transport.sent.size(); // skip the Suspend accept
        assert(!session.resumeIfSuspended(true) && starts == 5 && session.m_resumeAttempts == 1);
    }
}

static void suspendResumeInterleavings()
{
    // Even a matching accept cannot revive a superseded or stopped stream.
    for (unsigned scenario = 0; scenario < 7; ++scenario)
    {
        Fixture f;
        A2dpSession session(f.bt, f.clock);
        prepareSuspendedStream(session);
        unsigned polls = 0;
        bool cancelled = false;
        f.bt.setCancel([&] { return cancelled; });
        f.transport.onPump = [&] {
            assert(++polls == 1);
            f.clock.now += 10;
            if (scenario <= 2)
            {
                const std::uint8_t signal[] = {0,static_cast<std::uint8_t>(
                    scenario == 0 ? avdtp::kSuspend : scenario == 1 ? avdtp::kClose : avdtp::kAbort),4};
                session.onSignal(signal, sizeof signal);
            }
            else if (scenario == 3)
            {
                const std::uint8_t configure[] = {0,3,4,16,1,0,7,6,0,0,0x21,0x15,40,40};
                session.onSignal(configure, sizeof configure);
            }
            else if (scenario == 4) session.requestStop();
            else if (scenario == 5) cancelled = true;
            else f.bt.m_disconnected = true;
            const std::uint8_t accept[] = {static_cast<std::uint8_t>((session.m_label << 4) | 2),7};
            session.onSignal(accept, sizeof accept);
        };
        assert(!session.resumeIfSuspended(true) && polls == 1);
        if (scenario != 3) assert(session.suspended());
        if (scenario == 0) assert(session.m_resumeAttempts == 0 && !session.m_peerStarted);
        if (scenario == 1 || scenario == 2) assert(session.peerReleased() && session.m_media.closed);
        if (scenario == 3) assert(session.m_remoteSeid == 16 && !session.m_peerStarted);
    }
    // Pre-existing stop/cancel/link loss must not send or enter a wait.
    for (unsigned scenario = 0; scenario < 3; ++scenario)
    {
        Fixture f;
        A2dpSession session(f.bt, f.clock);
        prepareSuspendedStream(session);
        if (scenario == 0) session.requestStop();
        else if (scenario == 1) f.bt.setCancel([] { return true; });
        else f.bt.m_disconnected = true;
        const auto sent = f.transport.sent.size();
        assert(!session.resumeIfSuspended(true) && f.transport.sent.size() == sent && f.transport.pumps == 0);
    }
}

int main()
{
    suspendSourceResume();
    suspendResumeBackoff();
    suspendResumeInterleavings();
    discoveryHintsAndBonds();
    configurationCounteroffers();
    retiredChannelDisconnects();
    outgoingChannelStateReset();
    inboundChannelSurvivesOpen();
    startReleaseDoesNotResume();
    peerConfigurationSupersedesSetup();
    configureResponseGuards();
    avdtpFallbackPriorityAndDeadline();
    avdtpLifecycle();
    avdtpResumeInterleavings();
    avdtpDriveReleaseInterleavings();
    avdtpConfigurationFallback();
    avdtpEndpointFallback();
    fixedVoiceAlternate();
    wave3Stack();
    incomingDuringDisconnect();
    completedPeerIdentity();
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
