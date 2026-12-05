// SPDX-License-Identifier: AGPL-3.0-or-later
// Supervisor owns discovery/policy; each stream owns its USB fd and teardown.
#include "usb_headset.h"
#ifdef __PROSPERO__
#include "usb_headset_audio.h"
#include "call_mix.h"
#include "headset_volume.h"
#include <dev/usb/usb.h>
#include <dev/usb/usb_ioctl.h>
#include "usb_headset_rescue.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <sched.h>
#include <string>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include <vector>
extern "C" {
#include "game_audio.h"
#include "log.h"
#include "prefs.h"
#include "voice.h"
#include "voice_audio.h"
}

namespace {
constexpr unsigned kSlots = 2 * USB_AUDIO_TRANSFERS;
static_assert(kSlots <= USB_EP_MAX && kSlots <= 32, "USB slots must fit endpoint and bitmask limits");
static_assert(USB_AUDIO_PACKETS <= USB_FS_MAX_FRAMES &&
    USB_AUDIO_PACKETS * USB_AUDIO_STRIDE <= USB_FS_MAX_BUFSIZE, "USB transfer exceeds FS limits");
std::mutex g_mutex;
std::condition_variable g_finished;
std::vector<usb_headset_device> g_status;
UsbHeadsetRescue g_rescue;
std::atomic<bool> g_stop{false};
bool g_started = false, g_done = false;
// Reserved through handback, including renamed nodes. Guarded by g_mutex.
std::vector<std::pair<std::string, const void *>> g_nodes;

void unreserve_node(const std::string& node, const void *owner)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_nodes.erase(std::remove_if(g_nodes.begin(), g_nodes.end(),
        [&](const auto& entry) { return entry.first == node && entry.second == owner; }), g_nodes.end());
}
int probe_node(const std::string& node, const void *owner, bool& reserved)
{
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        reserved = true;
        for (const auto& entry : g_nodes)
            if (entry.first == node) {
                reserved = false;
                if (entry.second != owner) return -1;
                break;
            }
        if (reserved) g_nodes.push_back({node, owner});
    }
    int fd = ::open(node.c_str(), O_RDWR | O_NONBLOCK);
    if (fd < 0 && reserved) {
        int error = errno;
        unreserve_node(node, owner);
        reserved = false;
        errno = error;
    }
    return fd;
}

uint64_t now_us()
{
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}
uint64_t now_ms() { return now_us() / 1000; }
const char *speed_name(usb_audio_speed s) { return s == USB_AUDIO_HIGH ? "high" : s == USB_AUDIO_FULL ? "full" : "unknown"; }
bool unplug_error(int e) { return e == ENXIO || e == ENODEV || e == EIO; }

struct Device {
    usb_headset_device status{};
    uac_device desc{};
    usb_audio_speed speed = USB_AUDIO_UNKNOWN;
    int kernel = -1;
    unsigned retries = 0;
    uint64_t retry_at = 0;
    bool exhausted = false, handback_failed = false, absent = false;
    uint32_t plugtime = 0;
    char serial[128]{};
    usb_device_port_path port{};
    bool port_known = false;
    bool measured = false; // status.can_play/can_record reflect the measured stream geometry.
    std::vector<uint8_t> descriptors;
};

// Ownership includes AC parents, not incidental HID/MIDI interfaces.
int kernel_state(int fd, const uac_device& d)
{
    bool unknown = false, attached = false, found = false;
    for (unsigned i = 0; i < d.interface_count; i++) {
        if (d.interface_kind[i] != 1 && d.interface_kind[i] != 2) continue;
        found = true;
        int index = (int)i;
        if (!ioctl(fd, USB_IFACE_DRIVER_ACTIVE, &index)) attached = true;
        else if (errno != ENXIO) unknown = true;
    }
    return attached ? 1 : unknown || !found ? -1 : 0;
}

int control(int fd, uint8_t type, uint8_t request, uint16_t value, uint16_t index,
            uint8_t *data, uint16_t length, uint64_t deadline_ms = 0)
{
    if (deadline_ms && now_ms() >= deadline_ms) { errno = ETIMEDOUT; return -1; }
    usb_ctl_request c{};
    c.ucr_data = data;
    c.ucr_request.bmRequestType = type;
    c.ucr_request.bRequest = request;
    USETW(c.ucr_request.wValue, value);
    USETW(c.ucr_request.wIndex, index);
    USETW(c.ucr_request.wLength, length);
    if (ioctl(fd, USB_DO_REQUEST, &c)) return -1;
    if ((type & 0x80) && c.ucr_actlen != length) { errno = EPROTO; return -1; }
    return 0;
}
void put_le(uint8_t *p, uint32_t v, unsigned bytes)
{
    for (unsigned n = 0; n < bytes; n++) p[n] = (uint8_t)(v >> (8*n));
}

void product_name(int fd, uint8_t index, char *out, size_t cap, uint64_t deadline_ms = 0)
{
    if (!index) return;
    uint8_t s[256]{};
    // No short-OK flag: first request the length, then exactly that many bytes.
    if (control(fd, 0x80, 6, 0x0300 | index, 0x0409, s, 2, deadline_ms) || s[0] <= 2 || (s[0] & 1) || s[1] != 3) return;
    const unsigned len = s[0];
    if (control(fd, 0x80, 6, 0x0300 | index, 0x0409, s, (uint16_t)len, deadline_ms) || s[1] != 3 || s[0] != len) return;
    size_t n = 0;
    for (unsigned i = 2; i + 1 < len && n + 1 < cap; i += 2)
        out[n++] = s[i+1] || s[i] < 0x20 || s[i] > 0x7e ? '?' : (char)s[i];
    out[n] = 0;
}

bool read_device(int fd, const std::string& node, Device& d, uint64_t deadline_ms = 0)
{
    usb_device_descriptor ident{};
    int config = -1;
    bool audio = false;
    do {
        // USB_GET_DEVICEINFO is ENOTTY on PS5; identity comes from this descriptor.
        if (ioctl(fd, USB_GET_DEVICE_DESC, &ident)) break;
        d.status.vid = UGETW(ident.idVendor);
        d.status.pid = UGETW(ident.idProduct);
        if (!usb_audio_inventory_visible(d.status.vid, d.status.pid)) break;
        if (ioctl(fd, USB_GET_CONFIG, &config) || config < 0 || config >= 255) break;
        std::vector<uint8_t> bytes(65535);
        usb_gen_descriptor desc{};
        desc.ugd_data = bytes.data();
        desc.ugd_maxlen = (uint16_t)bytes.size();
        desc.ugd_config_index = (uint8_t)config;
        d.speed = UGETW(ident.bcdUSB) < 0x0200 ? USB_AUDIO_FULL : USB_AUDIO_UNKNOWN;
        if (ioctl(fd, USB_GET_FULL_DESC, &desc) || usb_audio_parse(bytes.data(), desc.ugd_actlen, &d.desc, d.speed) <= 0) break;
        d.descriptors.assign(bytes.begin(), bytes.begin() + desc.ugd_actlen);
        audio = true;
        d.status.uac_version = d.desc.version;
        // Unsupported alternates still belong in the stage-B inventory.
        if (!d.status.uac_version) {
            bool ac = false;
            for (size_t off = 9; off < desc.ugd_actlen; off += bytes[off]) {
                const uint8_t *p = bytes.data() + off;
                if (p[1] == 4) ac = p[5] == 1 && p[6] == 1;
                else if (ac && p[1] == 0x24 && p[0] >= 5 && p[2] == 1) {
                    d.status.uac_version = uac_le16(p + 3);
                    break;
                }
            }
        }
        snprintf(d.status.node, sizeof d.status.node, "%s", node.c_str());
        snprintf(d.status.name, sizeof d.status.name, "USB audio %04x:%04x", d.status.vid, d.status.pid);
        product_name(fd, ident.iProduct, d.status.name, sizeof d.status.name, deadline_ms);
        product_name(fd, ident.iSerialNumber, d.serial, sizeof d.serial, deadline_ms);
        d.port_known = !ioctl(fd, USB_GET_DEV_PORT_PATH, &d.port) &&
            d.port.udp_port_level > 0 && d.port.udp_port_level <= USB_DEVICE_PORT_PATH_MAX;
        if (ioctl(fd, USB_GET_PLUGTIME, &d.plugtime)) d.plugtime = 0;
        d.kernel = kernel_state(fd, d.desc);
        d.status.kernel_driver_attached = d.kernel > 0;
        d.status.can_play = usb_audio_can_play(&d.desc);
        d.status.can_record = usb_audio_can_record(&d.desc);
    } while (false);
    return audio;
}

// busy: another opener (e.g. the Bluetooth/DualSense search) holds the node.
bool inspect(const std::string& node, Device& d, bool& busy, const Device *known = nullptr)
{
    bool reserved;
    int fd = probe_node(node, nullptr, reserved);
    busy = fd < 0;
    if (fd < 0) return false;
    // Exhausted same-name nodes need only a cheap connection check until replugged.
    uint32_t plugtime = 0;
    const bool unchanged = known && !ioctl(fd, USB_GET_PLUGTIME, &plugtime) &&
        known->plugtime && plugtime == known->plugtime;
    bool audio = unchanged || read_device(fd, node, d);
    if (unchanged) d = *known;
    close(fd);
    if (reserved) unreserve_node(node, nullptr);
    return audio;
}

bool same_identity(const Device& a, const Device& b)
{
    return a.status.vid == b.status.vid && a.status.pid == b.status.pid &&
           (!a.serial[0] || !strcmp(a.serial, b.serial)) &&
           (!a.port_known || (b.port_known && a.port.udp_bus == b.port.udp_bus &&
            a.port.udp_port_level == b.port.udp_port_level &&
            !memcmp(a.port.udp_port_no, b.port.udp_port_no, a.port.udp_port_level)));
}
bool possibly_same_identity(const Device& a, const Device& b)
{
    // A failed optional identity query must not bypass the replug lockout.
    Device candidate = b;
    if (!candidate.serial[0]) snprintf(candidate.serial, sizeof candidate.serial, "%s", a.serial);
    if (!candidate.port_known) { candidate.port = a.port; candidate.port_known = a.port_known; }
    return same_identity(a, candidate);
}
bool ugen_names(std::vector<std::string>& names);

usb_audio_choices choices_now()
{
    return usb_audio_active_choices(prefs_get("speaker"), prefs_get("microphone"),
        prefs_get("usb_out_vid"), prefs_get("usb_out_pid"),
        prefs_get("usb_in_vid"), prefs_get("usb_in_pid"));
}
const char *policy_reason(const Device& d, int mode, int vid, int pid, bool retained_manual = false)
{
    auto choices = choices_now();
    if (mode == USB_AUDIO_MANUAL && (retained_manual || usb_audio_manual_match(d.status.vid, d.status.pid, vid, pid, &choices))) {
        vid = d.status.vid; pid = d.status.pid;
    }
    return usb_audio_policy_reason(mode, vid, pid, d.status.vid, d.status.pid, &d.desc, d.kernel);
}

enum usb_audio_lease_action lease_action(const Device& d, int mode, int vid, int pid, bool retained_manual = false)
{
    auto choices = choices_now();
    return usb_audio_lease_action(mode, retained_manual || usb_audio_manual_match(d.status.vid, d.status.pid, vid, pid, &choices),
        d.kernel, voice_wanted(), d.handback_failed,
        d.status.vid == 0x054c); // never lease any Sony device
}

struct Slot {
    const uac_format *format = nullptr;
    struct usb_audio_geometry geometry{};
    uint8_t buffer[USB_AUDIO_PACKETS][USB_AUDIO_STRIDE]{};
    void *pointers[USB_AUDIO_PACKETS]{};
    uint32_t lengths[USB_AUDIO_PACKETS]{};
    unsigned packets = 0, packet_bytes = 0, errors = 0;
    uint64_t submitted = 0, refill_due = 0;
    bool busy = false;
};
struct Counters {
    uint64_t ok[2]{}, errors[2]{}, underruns = 0, call = 0, mic_samples = 0;
    double squares = 0;
    unsigned peak = 0;
    uint64_t primed = 0, trimmed = 0, clipped = 0, refill_us = 0;
    unsigned queue_min = UINT32_MAX, queue_max = 0;
    double output_peak = 0;
};

class Stream {
  public:
    pthread_t thread{};
    // Commands/status shared with the supervisor, guarded by g_mutex.
    bool stop = false, done = false, ready = false, closing = false, handback_enumerating = false;
    bool requested_out = false, requested_in = false;
    bool actual_play = false, actual_record = false;
    int kernel = -1;
    // Immutable after launch. Never points into the supervisor's devices vector.
    int lease_mode = -1, lease_vid = 0, lease_pid = 0;
    usb_headset_device device{};
    // The supervisor may also observe removal before teardown starts.
    std::atomic<bool> gone{false};
    // Pump-owned results below: supervisor reads only after done + pthread_join.
    bool dead = false;
    usb_audio_speed speed = USB_AUDIO_UNKNOWN;
    unsigned recoveries = 0;
    bool leased = false, call_scoped = false;
    int rescue_slot = -1;
    Device identity{}; // Updated by handback rediscovery, including a changed ugen name.
    bool handback_seen = false, feed_out = false, feed_in = false, failed = false;
    uint64_t closed_at = 0;

    const char *role() const
    {
        return device.can_play ? (device.can_record ? "both" : "out") : "in";
    }
    bool stopping()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        return stop || g_stop;
    }
    bool retains_manual(int mode, int vid, int pid) const
    {
        return usb_audio_same_manual_policy(mode, vid, pid, lease_mode, lease_vid, lease_pid);
    }
    static void *run(void *arg)
    {
        auto& s = *static_cast<Stream *>(arg);
        Device d = s.identity;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            s.feed_out = s.requested_out;
            s.feed_in = s.requested_in;
        }
        bool ok = !s.stopping() && s.open_device(d);
        s.failed = !ok && !s.stopping();
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            s.kernel = d.kernel;
            s.actual_play = ok && s.formats.playback.present;
            s.actual_record = ok && s.formats.capture.present;
            s.ready = ok && !s.stop && !g_stop;
        }
        while (ok && !s.stopping()) {
            bool was_output = s.feed_out;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                s.feed_out = s.requested_out;
                s.feed_in = s.requested_in;
            }
            if (was_output != s.feed_out) {
                s.output_active = false;
                s.game_state = {};
                s.mixer.reset();
                // ga_release can wait 3 s for capture shutdown; keep the reader
                // until teardown so a picker change cannot stall this pump.
                if (s.feed_out && s.formats.playback.present && s.game_id < 0) s.game_id = ga_acquire_headset();
            }
            if (!s.pump()) { s.failed = true; break; }
        }
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            s.ready = false;
            s.closing = true;
        }
        s.close_device();
        s.closed_at = now_ms();
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            s.done = true;
        }
        return nullptr;
    }

    bool open_device(Device& d)
    {
        identity = d;
        formats = d.desc;
        formats.playback.present = device.can_play;
        formats.capture.present = device.can_record;
        speed = d.speed;
        recoveries = d.retries;
        fd = ::open(device.node, O_RDWR | O_NONBLOCK);
        if (fd < 0) {
            int error = errno;
            dead = unplug_error(error);
            if (usb_audio_device_gone(error)) gone = true;
            return false;
        }
        // Re-read identity, connection generation and descriptors on this exact fd.
        Device fresh;
        errno = 0;
        bool read = read_device(fd, device.node, fresh);
        if (!read && usb_audio_device_gone(errno)) gone = true;
        if (!read || !same_identity(d, fresh) ||
            (d.plugtime && fresh.plugtime && d.plugtime != fresh.plugtime) ||
            memcmp(&d.desc, &fresh.desc, sizeof d.desc)) {
            LOG("USB audio %s: reopen identity/descriptors changed", device.name);
            dead = true;
            return false;
        }
        identity = fresh;
        d.kernel = fresh.kernel;
        d.status.kernel_driver_attached = d.kernel > 0;
        int mode = prefs_get("usb_headset"), vid = prefs_get("usb_headset_vid"), pid = prefs_get("usb_headset_pid");
        const char *reason = policy_reason(d, mode, vid, pid, retains_manual(mode, vid, pid));
        d.status.eligible = !*reason;
        if (*reason) {
            snprintf(d.status.reason, sizeof d.status.reason, "%s", reason);
            return false;
        }
        if (lease_action(d, mode, vid, pid, retains_manual(mode, vid, pid)) == USB_AUDIO_RELEASE) return false;
        call_scoped = d.kernel > 0;
        // When possible, time an alternate that fits both speeds. An HS-only
        // best format must not prevent measuring an FS device's S16 fallback.
        struct usb_audio_geometry probe_geometry{};
        if (speed == USB_AUDIO_UNKNOWN &&
            ((formats.playback.present && !usb_audio_geometry(&formats.playback, USB_AUDIO_FULL, &probe_geometry)) ||
             (!formats.playback.present && formats.capture.present &&
              !usb_audio_geometry(&formats.capture, USB_AUDIO_FULL, &probe_geometry)))) {
            uac_device probe{};
            if (usb_audio_parse(fresh.descriptors.data(), fresh.descriptors.size(), &probe, USB_AUDIO_FULL) <= 0) return false;
            if (((formats.playback.present && probe.playback.present) ||
                 (!formats.playback.present && probe.capture.present)) &&
                !*usb_audio_reason(&probe))
                formats = probe;
        }
        if (call_scoped && !takeover()) return false;
        // Measure first, then reselect with the actual bus geometry if necessary.
        for (unsigned attempt = 0; attempt < 2; attempt++) {
            for (unsigned i = 0; i < kSlots; i++) {
                const uac_format *f = i < USB_AUDIO_TRANSFERS ? &formats.playback : &formats.capture;
                slots[i].format = f->present ? f : nullptr;
            }
            uac_format *directions[] = {&formats.playback, &formats.capture};
            for (uac_format *f : directions) {
                if (!f->present) continue;
                touched[f->interface_index] = true;
                if (!alt(f->interface_index, formats.zero_alt[f->interface_index])) return false;
            }
            for (uac_format *f : directions)
                if (f->present && f->version == 0x200 && !clock_rate(*f)) return false;
            // UAC1 endpoint frequency control is available after choosing the alternate.
            for (const uac_format *f : directions)
                if (f->present && (!alt(f->interface_index, f->alt_index) ||
                                  (f->version < 0x200 && !endpoint_rate(*f)))) return false;
            usb_fs_init init{};
            init.pEndpoints = endpoints;
            init.ep_index_max = kSlots;
            if (!io(USB_FS_INIT, &init, "USB_FS_INIT")) return false;
            initialized = true;
            for (unsigned i = 0; i < kSlots; i++) {
                Slot& s = slots[i];
                if (!s.format) continue;
                usb_fs_open op{};
                op.ep_index = (uint8_t)i;
                op.ep_no = s.format->endpoint;
                op.max_frames = USB_AUDIO_PACKETS; // literal packet count; never PRE_SCALE
                op.max_bufsize = USB_AUDIO_PACKETS * s.format->packet_capacity;
                if (!io(USB_FS_OPEN, &op, "USB_FS_OPEN")) return false;
                opened |= 1u << i;
                if (op.max_frames < USB_AUDIO_PACKETS || op.max_packet_length < s.format->packet_capacity ||
                    op.max_bufsize < USB_AUDIO_PACKETS * s.format->packet_capacity) return false;
            }
            if (speed == USB_AUDIO_UNKNOWN && !measure_speed()) return false;
            uac_device selected{};
            if (usb_audio_parse(fresh.descriptors.data(), fresh.descriptors.size(), &selected, speed) <= 0) return false;
            selected.playback.present = selected.playback.present && device.can_play;
            selected.capture.present = selected.capture.present && device.can_record;
            if (!same_stream_format(selected.playback, formats.playback) ||
                !same_stream_format(selected.capture, formats.capture)) {
                if (attempt || (!selected.playback.present && !selected.capture.present) ||
                    *usb_audio_reason(&selected)) return false;
                for (unsigned i = 0; i < kSlots; i++)
                    if (opened & (1u << i)) {
                        usb_fs_close c{}; c.ep_index = (uint8_t)i;
                        if (!io(USB_FS_CLOSE, &c, "USB_FS_CLOSE")) return false;
                    }
                opened = 0;
                usb_fs_uninit u{};
                if (!io(USB_FS_UNINIT, &u, "USB_FS_UNINIT")) return false;
                initialized = false;
                for (const uac_format *f : directions)
                    if (f->present && !alt(f->interface_index, formats.zero_alt[f->interface_index])) return false;
                formats = selected;
                if (call_scoped && !takeover()) return false;
                continue;
            }
            for (Slot& s : slots) {
                if (!s.format) continue;
                if (!usb_audio_geometry(s.format, speed, &s.geometry)) return false;
                s.packets = s.geometry.packets;
                s.packet_bytes = (s.format->endpoint & 0x80) ? s.format->packet_capacity : s.geometry.bytes;
            }
            break;
        }
        scheduled[0] = scheduled[1] = 0;
        if (formats.playback.present && feed_out) {
            game_id = ga_acquire_headset(); // no game capture for a mic-only device
            if (game_id < 0) LOG("USB audio %s: no game capture reader available; continuing with call audio", device.name);
        }
        open_volume();
        mixer.reset();
        LOG("USB audio %s: open %04x:%04x role %s UAC %04x measured speed %s; OUT EP %02x %uch %ubit/%ubyte interval %u %u packets/8ms; IN EP %02x %uch %ubit/%ubyte interval %u %u packets/8ms; recoveries %u",
            device.name, device.vid, device.pid, role(), device.uac_version, speed_name(speed),
            formats.playback.endpoint, formats.playback.channels, formats.playback.bits, formats.playback.subslot,
            formats.playback.interval, slots[0].packets, formats.capture.endpoint, formats.capture.channels,
            formats.capture.bits, formats.capture.subslot, formats.capture.interval, slots[USB_AUDIO_TRANSFERS].packets, recoveries);
        // Prepare every buffer before starting either direction: game/voice locks
        // must not delay the first IN start after OUT has already started.
        for (unsigned i = 0; i < kSlots; i++)
            if (slots[i].format) prepare(i, false);
        last_report = now_us();
        for (unsigned n = 0; n < USB_AUDIO_TRANSFERS; n++)
            for (unsigned i : {n, n + USB_AUDIO_TRANSFERS})
                if (slots[i].format && !start(i)) return false;
        return true;
    }

    bool pump()
    {
        uint64_t now = now_ms();
        for (unsigned i = 0; i < kSlots; i++)
            if (slots[i].busy && now - slots[i].submitted >= 500) {
                LOG("USB audio %s: slot %u stalled (500 ms)", device.name, i);
                return false;
            }
        usb_fs_complete complete{};
        if (ioctl(fd, USB_FS_COMPLETE, &complete)) {
            int error = errno;
            if (error != EBUSY && error != EINTR) { failed_ioctl("USB_FS_COMPLETE", error); return false; }
            usleep(250);
        } else {
            unsigned i = complete.ep_index;
            if (i >= kSlots || !slots[i].busy) return false;
            Slot& s = slots[i];
            s.busy = false;
            unsigned input = i >= USB_AUDIO_TRANSFERS;
            bool bad = endpoints[i].status || endpoints[i].aFrames != s.packets;
            if (!bad) {
                for (unsigned p = 0; p < s.packets; p++) {
                    unsigned bytes = s.lengths[p];
                    if (bytes > s.packet_bytes || bytes % (s.format->channels * s.format->subslot) ||
                        (!input && bytes != s.packet_bytes)) { bad = true; break; }
                }
            }
            if (bad) {
                counts.errors[input] += s.packets;
                if (++s.errors >= 8) {
                    LOG("USB audio %s: slot %u failed 8 consecutive transfers, status %d", device.name, i, endpoints[i].status);
                    return false;
                }
            } else {
                s.errors = 0;
                counts.ok[input] += s.packets;
                if (input) receive(s);
            }
            if (!submit(i, false)) return false;
        }
        uint64_t report_now = now_us(), elapsed = report_now - last_report;
        if (elapsed >= 5000000) {
            uint64_t expected = formats.playback.present ? elapsed * slots[0].geometry.packets / 8000 : 0;
            LOG("USB audio %s: role %s speed %s window %.1f ms OUT expected/delivered %llu/%llu IN %llu err %llu/%llu refill max %.2f ms game queue min/max %.1f/%.1f ms primed/zero-filled %llu/%llu frames trimmed %llu frames call %llu frames pre-encode %.2f dBFS clipped %llu volume %d mic RMS %.1f peak %u recoveries %u",
                device.name, role(), speed_name(speed), elapsed / 1000.0, (unsigned long long)expected,
                (unsigned long long)counts.ok[0], (unsigned long long)counts.ok[1],
                (unsigned long long)counts.errors[0], (unsigned long long)counts.errors[1],
                counts.refill_us / 1000.0, counts.queue_min == UINT32_MAX ? 0 : counts.queue_min / 48.0,
                counts.queue_max / 48.0, (unsigned long long)counts.primed,
                (unsigned long long)counts.underruns, (unsigned long long)counts.trimmed, (unsigned long long)counts.call,
                counts.output_peak > 0 ? 20 * log10(counts.output_peak) : -INFINITY,
                (unsigned long long)counts.clipped, prefs_get("headset_volume"),
                counts.mic_samples ? sqrt(counts.squares / counts.mic_samples) : 0, counts.peak, recoveries);
            counts = {};
            last_report = report_now;
        }
        return true;
    }

    void close_device()
    {
        // Release the call first, even if cleanup fails. Only this worker touches fd.
        // Keep the handback obligation for EIO, but never reset a removed device.
        const bool cleanup = fd >= 0 && !gone;
        const uint64_t cleanup_deadline = now_ms() + 2000;
        for (unsigned i = 0; i < kSlots && cleanup && !gone && now_ms() < cleanup_deadline; i++)
            if (opened & (1u << i)) {
                usb_fs_stop stop{}; stop.ep_index = (uint8_t)i;
                io(USB_FS_STOP, &stop, "USB_FS_STOP");
            }
        for (unsigned i = 0; i < kSlots && cleanup && !gone && now_ms() < cleanup_deadline; i++)
            if (opened & (1u << i)) {
                usb_fs_close c{}; c.ep_index = (uint8_t)i;
                io(USB_FS_CLOSE, &c, "USB_FS_CLOSE");
            }
        if (initialized && cleanup && !gone && now_ms() < cleanup_deadline) {
            usb_fs_uninit u{}; io(USB_FS_UNINIT, &u, "USB_FS_UNINIT");
        }
        for (unsigned attempt = 0; attempt < 3 && cleanup && !gone && now_ms() < cleanup_deadline; attempt++) {
            restore_volume(cleanup_deadline);
            restore_clocks(cleanup_deadline);
            restore_selectors(cleanup_deadline);
            if (!mute_dirty && !volume_dirty[0] && !volume_dirty[1] && !volume_dirty[2] &&
                saved_clocks.empty() && saved_selectors.empty()) break;
            if (attempt < 2 && now_ms() + 10 < cleanup_deadline) usleep(10000);
        }
        if (mute_dirty || volume_dirty[0] || volume_dirty[1] || volume_dirty[2] ||
            !saved_clocks.empty() || !saved_selectors.empty())
            LOG("USB audio %s: handback controls unresolved mute %d volume mask %u clocks %zu selectors %zu",
                device.name, mute_dirty, (unsigned)volume_dirty[0] | ((unsigned)volume_dirty[1] << 1) |
                ((unsigned)volume_dirty[2] << 2), saved_clocks.size(), saved_selectors.size());
        for (unsigned i = 0; i < formats.interface_count && cleanup && !gone && now_ms() < cleanup_deadline; i++)
            if (touched[i]) alt(i, formats.zero_alt[i]);
        int handback_fd = g_rescue.release(rescue_slot);
        rescue_slot = -1;
        uint64_t enum_began = now_ms();
        bool do_enumerate = false;
        if (usb_audio_needs_handback(leased, gone) && fd >= 0 && handback_fd == fd) {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (!gone) {
                handback_enumerating = true;
                do_enumerate = true;
            }
        }
        if (do_enumerate) {
            int zero = 0;
            int rc = ioctl(fd, USB_DEVICEENUMERATE, &zero), error = rc ? errno : 0;
            if (usb_audio_device_gone(error)) gone = true;
            LOG("USB audio %s: re-enumerate rc %d errno %d (%llu ms)", device.name, rc, error,
                (unsigned long long)(now_ms() - enum_began));
        }
        if (fd >= 0) {
            // A crash handler that claimed the fd owns it through process exit.
            if (!leased || handback_fd == fd) ::close(fd);
            fd = -1;
        }
        if (game_id >= 0) { ga_release(game_id); game_id = -1; }
        if (usb_audio_needs_handback(leased, gone)) {
            uint64_t verify_began = now_ms();
            const uint64_t verify_deadline = verify_began + 6000;
            bool verified = false;
            do {
                uint64_t now = now_ms();
                if (now >= verify_deadline) break;
                uint64_t sleep_ms = std::min<uint64_t>(100, verify_deadline - now);
                usleep((useconds_t)(sleep_ms * 1000));
                if (now_ms() >= verify_deadline) break;
                handback_seen = false; // Baseline only a device present at the end of verification.
                std::vector<std::string> names;
                if (!ugen_names(names)) continue;
                for (const auto& node : names) {
                    if (now_ms() >= verify_deadline) break;
                    // Read the descriptor first: leave unrelated devices alone.
                    bool reserved;
                    int probe = probe_node(node, this, reserved);
                    if (probe < 0) continue;
                    usb_device_descriptor id{};
                    Device found;
                    bool match = !ioctl(probe, USB_GET_DEVICE_DESC, &id) &&
                        UGETW(id.idVendor) == device.vid && UGETW(id.idProduct) == device.pid &&
                        read_device(probe, node, found, verify_deadline) && same_identity(identity, found);
                    bool all_reattached = match && detached_reattached(probe, found.desc);
                    ::close(probe);
                    if (!match && reserved) unreserve_node(node, this);
                    if (!match) continue;
                    identity = found;
                    handback_seen = true;
                    verified = all_reattached;
                    if (verified) break;
                }
            } while (!verified && now_ms() < verify_deadline);
            identity.handback_failed = !verified;
            identity.exhausted = !verified;
            LOG("USB audio %s: re-enumeration %s after %llu ms", device.name,
                verified ? "verified" : "timed out", (unsigned long long)(now_ms() - verify_began));
            LOG("USB audio %s: %s", device.name,
                verified ? "handed back to PS5" : "handback not verified");
        }
    }

  private:
    int fd = -1, game_id = -1;
    uac_device formats{};
    bool touched[256]{}, detached[256]{}, initialized = false;
    unsigned opened = 0;
    usb_fs_endpoint endpoints[kSlots]{};
    Slot slots[kSlots];
    CallMix mixer;
    headset_volume volume{};
    usb_audio_game_state game_state{};
    uint32_t random = 0x75ac1234u;
    Counters counts;
    float game_buf[USB_AUDIO_FRAMES * 2]{};
    int16_t call_buf[USB_AUDIO_FRAMES * 2]{};
    int16_t mic_buf[USB_AUDIO_PACKETS * (USB_AUDIO_STRIDE / 2)]{};
    uint64_t last_report = 0;
    uint64_t scheduled[2]{};

    struct VolumeRange { int min = 0, max = 0, resolution = 0; };
    struct VolumeChannel {
        VolumeRange ranges[16];
        unsigned count = 0;
        int min = 32767, max = -32768;
    };
    uac_feature feature{};
    bool controls_diagnosed = false;
    VolumeChannel hardware_channels[3];
    bool hardware_volume = false, hardware_known = false, hardware_muted = false, hardware_settled = false;
    bool mute_dirty = false, volume_dirty[3]{}, saved_mute_valid = false, saved_volume_valid[3]{};
    uint8_t saved_mute = 0;
    int applied_volume = -1, hardware_current[3]{}, saved_volume[3]{};
    bool output_active = false;
    unsigned volume_fallback_pending = 0;
    struct SavedSelector { uint16_t index; uint8_t pin; };
    std::vector<SavedSelector> saved_selectors;
    struct SavedClock { uint16_t index; uint32_t rate; };
    std::vector<SavedClock> saved_clocks;

    static bool same_stream_format(const uac_format& a, const uac_format& b)
    {
        if (a.present != b.present) return false;
        if (!a.present) return true;
        return a.interface_number == b.interface_number && a.interface_index == b.interface_index &&
               a.alt_setting == b.alt_setting && a.alt_index == b.alt_index &&
               a.control_interface == b.control_interface && a.control_index == b.control_index &&
               a.endpoint == b.endpoint && a.interval == b.interval && a.sync_type == b.sync_type &&
               a.feedback_endpoint == b.feedback_endpoint && a.channels == b.channels &&
               a.subslot == b.subslot && a.bits == b.bits && a.terminal == b.terminal &&
               a.version == b.version && a.max_packet_size == b.max_packet_size &&
               a.packet_capacity == b.packet_capacity;
    }
    bool detached_reattached(int probe, const uac_device& found) const
    {
        bool any = false;
        for (unsigned i = 0; i < formats.interface_count; i++) {
            if (!detached[i]) continue;
            any = true;
            uint8_t iface_num = formats.interface_number[i];
            int found_idx = -1;
            for (unsigned j = 0; j < found.interface_count; j++)
                if (found.interface_number[j] == iface_num) { found_idx = (int)j; break; }
            if (found_idx < 0 || ioctl(probe, USB_IFACE_DRIVER_ACTIVE, &found_idx)) return false;
        }
        return any;
    }

    int hardware_value(unsigned channel, int step)
    {
        const auto& c = hardware_channels[channel];
        int target = usb_audio_volume_value(step, c.min, c.max, 0), value = c.min;
        for (unsigned i = 0; i < c.count; i++) {
            const auto& r = c.ranges[i];
            if (r.min > target) continue;
            int candidate = std::min(target, r.max);
            if (r.resolution > 0) candidate = r.min + (candidate-r.min) / r.resolution * r.resolution;
            value = std::max(value, candidate);
        }
        return value;
    }
    void restore_volume(uint64_t deadline)
    {
        if (!feature.id || fd < 0 || gone) return;
        const uint16_t index = (uint16_t)(feature.id << 8) | formats.playback.control_interface;
        auto write_mute = [&](uint8_t m) {
            if (!mute_dirty || !saved_mute_valid || gone || now_ms() >= deadline) return;
            if (!control(fd, 0x21, 1, 0x0100, index, &m, 1, deadline)) mute_dirty = false;
            else if (usb_audio_device_gone(errno)) gone = true;
        };
        auto write_vols = [&] {
            for (unsigned ch = 0; ch < 3 && !gone && now_ms() < deadline; ch++) {
                if (!volume_dirty[ch] || !saved_volume_valid[ch]) continue;
                uint8_t bytes[2];
                put_le(bytes, (uint16_t)saved_volume[ch], 2);
                if (!control(fd, 0x21, 1, (uint16_t)(0x0200u | ch), index, bytes, 2, deadline)) volume_dirty[ch] = false;
                else if (usb_audio_device_gone(errno)) gone = true;
            }
        };
        if (saved_mute_valid && saved_mute) { write_mute(saved_mute); write_vols(); }
        else { write_vols(); write_mute(saved_mute); }
    }
    void diagnose_controls()
    {
        if (controls_diagnosed || stopping() || gone) return;
        controls_diagnosed = true;
        const auto& bytes = identity.descriptors;
        int ac = -1;
        uint16_t version = 0;
        for (size_t off = 9; off < bytes.size() && !gone && !stopping(); off += bytes[off]) {
            const uint8_t *d = bytes.data() + off;
            if (d[1] == 4) {
                ac = d[3] == 0 && d[5] == 1 && d[6] == 1 ? d[2] : -1;
                version = 0;
            } else if (ac >= 0 && d[1] == 0x24) {
                if (d[2] == 1 && d[0] >= 5) version = uac_le16(d + 3);
                // Raw bytes include every source ID and controls, including
                // unsupported entities needed to diagnose a rejected path.
                char hex[3 * 255 + 1]{};
                for (unsigned n = 0; n < d[0]; n++) snprintf(hex + 3*n, 4, "%02x ", d[n]);
                LOG("USB audio %s: AC %d UAC %04x subtype %u descriptor %s", device.name, ac, version, d[2], hex);
                if ((d[2] == 2 || d[2] == 3) && d[0] >= 6) {
                    LOG("USB audio %s: AC %d %s terminal %u type %04x source %u", device.name, ac,
                        d[2] == 2 ? "input" : "output", d[3], uac_le16(d + 4), d[2] == 3 && d[0] >= 8 ? d[7] : 0);
                } else if ((d[2] == 4 || d[2] == 5) && d[0] >= 5) {
                    LOG("USB audio %s: AC %d %s unit %u pins %u", device.name, ac,
                        d[2] == 4 ? "mixer" : "selector", d[3], d[4]);
                    for (unsigned pin = 0; pin < d[4] && 5 + pin < d[0]; pin++)
                        LOG("USB audio %s: AC %d unit %u pin %u source %u", device.name, ac, d[3], pin + 1, d[5 + pin]);
                } else if (d[2] == 6 && d[0] >= 5) {
                    LOG("USB audio %s: AC %d feature unit %u source %u", device.name, ac, d[3], d[4]);
                }
                if (d[2] != 6 || d[0] < 7 || (version != 0x200 && !(version >= 0x100 && version < 0x200))) continue;
                unsigned width = version == 0x200 ? 4 : d[5];
                unsigned start = version == 0x200 ? 5 : 6;
                if (!width || width > 4 || d[0] < start + width + 1 || (d[0] - start - 1) % width) continue;
                const unsigned channels = (d[0] - start - 1) / width;
                const uint16_t index = (uint16_t)((unsigned)d[3] << 8) | (uint16_t)ac;
                for (unsigned ch = 0; ch < channels && !gone && !stopping(); ch++) {
                    uint32_t bits = uac_le(d + start + ch*width, width);
                    for (unsigned cs = 1; cs <= 2 && !gone && !stopping(); cs++) {
                        unsigned access = version == 0x200 ? (bits >> (2*(cs-1))) & 3 : (bits >> (cs-1)) & 1;
                        if (!access || (version == 0x200 && access == 2)) continue;
                        uint8_t value[2]{};
                        int rc = control(fd, 0xa1, version == 0x200 ? 1 : 0x81,
                            (uint16_t)((cs << 8) | ch), index, value, (uint16_t)cs, now_ms() + 250);
                        int error = rc ? errno : 0;
                        LOG("USB audio %s: AC %d FU %u source %u channel %u %s GET_CUR rc %d errno %d value %d",
                            device.name, ac, d[3], d[4], ch, cs == 1 ? "mute" : "volume (1/256 dB)",
                            rc, error, cs == 1 ? value[0] : (int16_t)uac_le16(value));
                        if (rc && usb_audio_device_gone(error)) gone = true;
                    }
                }
            }
        }
    }
    void open_volume()
    {
        diagnose_controls();
        if (!formats.playback.present || stopping() || gone) return;
        const char *reason;
        feature = uac_playback_feature_reason(identity.descriptors.data(), identity.descriptors.size(), &formats.playback, &reason);
        LOG("USB audio %s: playback terminal %u AC %u FU %u: %s", device.name,
            formats.playback.terminal, formats.playback.control_interface, feature.id, reason);
        if (!feature.id) return;
        const bool uac2 = formats.playback.version == 0x200;
        const uint8_t get_cur = uac2 ? 1 : 0x81;
        const uint16_t index = (uint16_t)(feature.id << 8) | formats.playback.control_interface;
        const uint64_t deadline = now_ms() + 1500;
        if (feature.mute) {
            uint8_t m = 0;
            if (control(fd, 0xa1, get_cur, 0x0100, index, &m, 1, deadline)) return;
            saved_mute = m;
            saved_mute_valid = true;
        }
        for (unsigned ch = 0; ch < 3; ch++) {
            if (!(feature.volume_mask & (1u << ch))) continue;
            auto& c = hardware_channels[ch];
            uint8_t bytes[2 + 6 * 16]{};
            if (uac2) {
                if (control(fd, 0xa1, 2, 0x0200 | ch, index, bytes, 2, deadline)) return;
                unsigned count = uac_le16(bytes);
                if (!count || count > 16 ||
                    control(fd, 0xa1, 2, 0x0200 | ch, index, bytes, (uint16_t)(2 + 6*count), deadline) ||
                    uac_le16(bytes) != count) return;
                c.count = count;
                for (unsigned i = 0; i < count; i++) {
                    const uint8_t *p = bytes + 2 + 6*i;
                    c.ranges[i] = {(int16_t)uac_le16(p), (int16_t)uac_le16(p+2), (int16_t)uac_le16(p+4)};
                }
            } else {
                c.count = 1;
                int values[3];
                for (unsigned n = 0; n < 3; n++) {
                    if (control(fd, 0xa1, (uint8_t)(0x82+n), 0x0200 | ch, index, bytes, 2, deadline)) return;
                    values[n] = (int16_t)uac_le16(bytes);
                }
                c.ranges[0] = {values[0], values[1], values[2]};
            }
            for (unsigned i = 0; i < c.count; i++) {
                const auto& r = c.ranges[i];
                if (r.min > r.max || r.resolution < 0) return;
                c.min = std::min(c.min, r.min);
                c.max = std::max(c.max, r.max);
                LOG("USB audio %s: FU %u channel %u volume range %.2f..%.2f dB step %.2f dB",
                    device.name, feature.id, ch, r.min / 256.0, r.max / 256.0, r.resolution / 256.0);
            }
            if (c.min > std::min(0, c.max)) return;
            if (control(fd, 0xa1, get_cur, (uint16_t)(0x0200u | ch), index, bytes, 2, deadline)) return;
            hardware_current[ch] = saved_volume[ch] = (int16_t)uac_le16(bytes);
            saved_volume_valid[ch] = true;
        }
        hardware_volume = true;
        apply_volume();
    }
    void apply_volume()
    {
        int step = prefs_get("headset_volume");
        if (!hardware_volume || (applied_volume == step && hardware_settled)) return;
        applied_volume = step; // A failed optional control disables hardware volume below, so no 8 ms spin.
        uint16_t index = (uint16_t)(feature.id << 8) | formats.playback.control_interface;
        const uint64_t deadline = now_ms() + 1000;
        bool ok = true, settled = true;
        // The first apply writes mute whatever we assume, so a DAC left muted gets unmuted.
        if (feature.mute && step && (hardware_muted || !hardware_known)) {
            uint8_t muted = 0;
            mute_dirty = true;
            if (control(fd, 0x21, 1, 0x0100, index, &muted, 1, deadline)) {
                if (usb_audio_device_gone(errno)) gone = true;
                ok = false;
            } else {
                hardware_muted = false;
            }
        }
        int applied[3]{};
        for (unsigned ch = 0; ok && ch < 3; ch++) {
            if (!(feature.volume_mask & (1u << ch))) continue;
            const auto& c = hardware_channels[ch];
            const int target = step ? hardware_value(ch, step) : c.min;
            applied[ch] = target;
            if (hardware_known && c.count == 1) {
                // ponytail: a whole 4 dB step at once clicks on DACs that apply SET_CUR instantly.
                // Move about 0.5 dB per 8 ms transfer (~64 ms per step) on the range's grid. Multi-range
                // UAC2 devices still jump (gaps between ranges); ramp them if one turns up clicking.
                // Ceiling: up to 3 synchronous controls per call on the pump thread while ramping.
                const int res = c.ranges[0].resolution > 0 ? c.ranges[0].resolution : 1;
                const int ramp = (128 + res - 1) / res * res;
                applied[ch] = hardware_current[ch] + std::clamp(target - hardware_current[ch], -ramp, ramp);
                if (applied[ch] == hardware_current[ch]) continue;
            } else if (hardware_known && applied[ch] == hardware_current[ch]) {
                continue;
            }
            if (applied[ch] != target) settled = false;
            uint8_t bytes[2];
            put_le(bytes, (uint16_t)applied[ch], 2);
            volume_dirty[ch] = true;
            if (control(fd, 0x21, 1, 0x0200 | ch, index, bytes, 2, deadline)) {
                if (usb_audio_device_gone(errno)) gone = true;
                ok = false;
            } else {
                hardware_current[ch] = applied[ch];
            }
        }
        hardware_known = true;
        hardware_settled = settled;
        if (feature.mute && ok && !step && settled && !hardware_muted) { // Mute once at the bottom.
            uint8_t muted = 1;
            mute_dirty = true;
            if (control(fd, 0x21, 1, 0x0100, index, &muted, 1, deadline)) {
                if (usb_audio_device_gone(errno)) gone = true;
                ok = false;
            } else {
                hardware_muted = true;
            }
        }
        if (!ok) {
            hardware_volume = false;
            if (output_active) {
                // No ramp from unity: every replacement buffer must be attenuated
                // before full-scale hardware can expose it.
                volume = {headset_volume_gain(step), 1};
                volume_fallback_pending = (1u << USB_AUDIO_TRANSFERS) - 1;
            } else {
                finish_volume_fallback();
            }
            LOG("USB audio %s: FU volume failed; using digital volume", device.name);
            return;
        }
        if (settled) LOG("USB audio %s: FU %u volume step %d applied master/L/R %.2f/%.2f/%.2f dB mask %u mute %d",
            device.name, feature.id, step, applied[0] / 256.0, applied[1] / 256.0, applied[2] / 256.0,
            feature.volume_mask, !step && feature.mute);
    }

    void finish_volume_fallback()
    {
        // Preserve original controls for close_device(), including failed writes.
        const uint16_t index = (uint16_t)(feature.id << 8) | formats.playback.control_interface;
        const uint64_t deadline = now_ms() + 1000;
        unsigned written = 0;
        int stuck = 0;
        bool failed_channel = false;
        for (unsigned ch = 0; ch < 3 && !gone && !stopping() && now_ms() < deadline; ch++) {
            if (!(feature.volume_mask & (1u << ch))) continue;
            uint8_t bytes[2];
            const int target = hardware_value(ch, 10);
            put_le(bytes, (uint16_t)target, 2);
            volume_dirty[ch] = true;
            if (control(fd, 0x21, 1, (uint16_t)(0x0200u | ch), index, bytes, 2, deadline)) {
                if (usb_audio_device_gone(errno)) gone = true;
                stuck = hardware_current[ch];
                failed_channel = true;
            } else {
                hardware_current[ch] = target;
                written |= 1u << ch;
            }
        }
        if (failed_channel) {
            for (unsigned ch = 0; ch < 3 && !gone && !stopping() && now_ms() < deadline; ch++) {
                if (!(written & (1u << ch))) continue;
                bool supported = false;
                const auto& c = hardware_channels[ch];
                for (unsigned n = 0; n < c.count; n++) {
                    const auto& r = c.ranges[n];
                    supported |= stuck >= r.min && stuck <= r.max &&
                        (!r.resolution || (stuck - r.min) % r.resolution == 0);
                }
                uint8_t bytes[2];
                put_le(bytes, (uint16_t)stuck, 2);
                if (supported && !control(fd, 0x21, 1, (uint16_t)(0x0200u | ch), index, bytes, 2, deadline))
                    hardware_current[ch] = stuck;
                else {
                    if (supported && usb_audio_device_gone(errno)) gone = true;
                    LOG("USB audio %s: fallback channel %u could not align to %.2f dB", device.name, ch, stuck / 256.0);
                }
            }
        }
        if (feature.mute && !gone && !stopping() && now_ms() < deadline) {
            uint8_t muted = 0;
            mute_dirty = true;
            if (control(fd, 0x21, 1, 0x0100, index, &muted, 1, deadline) && usb_audio_device_gone(errno)) gone = true;
        }
    }

    bool takeover()
    {
        uint8_t indices[256];
        unsigned count = usb_audio_detach_list(&formats, indices);
        if (!count) return false;
        for (unsigned n = 0; n < count; n++) {
            int mode = prefs_get("usb_headset"), vid = prefs_get("usb_headset_vid"), pid = prefs_get("usb_headset_pid");
            if (stopping() || lease_action(identity, mode, vid, pid, retains_manual(mode, vid, pid)) != USB_AUDIO_TAKE)
                return false;
            int index = indices[n];
            // Query immediately before each detach, especially after AC has
            // released child AS drivers. These are indices, not interface numbers.
            int rc = ioctl(fd, USB_IFACE_DRIVER_ACTIVE, &index), error = rc ? errno : 0;
            LOG("USB audio %s: takeover iface %u active rc %d errno %d", device.name, indices[n], rc, error);
            if (rc) {
                if (error == ENXIO) continue;
                failed_ioctl("takeover ACTIVE", error);
                return false;
            }
            if (rescue_slot < 0) {
                rescue_slot = g_rescue.reserve();
                if (rescue_slot < 0) return false;
            }
            index = indices[n];
            rc = g_rescue.detach(rescue_slot, fd, &index);
            error = rc ? errno : 0;
            if (!rc) { detached[indices[n]] = true; leased = true; }
            LOG("USB audio %s: detached iface %u %s errno %d", device.name, indices[n], rc ? "failed" : "ok", error);
            if (rc) { failed_ioctl("takeover DETACH", error); return false; }
        }
        return true;
    }

    void failed_ioctl(const char *what, int error)
    {
        dead |= unplug_error(error);
        if (usb_audio_device_gone(error)) gone = true;
        LOG("USB audio %s: %s errno %d", device.name, what, error);
    }
    bool io(unsigned long request, void *arg, const char *what)
    {
        if (!ioctl(fd, request, arg)) return true;
        failed_ioctl(what, errno);
        return false;
    }
    bool ctl(uint8_t type, uint8_t request, uint16_t value, uint16_t index, uint8_t *data, uint16_t len,
             const char *operation, uint64_t deadline_ms = 0)
    {
        if (!control(fd, type, request, value, index, data, len, deadline_ms)) return true;
        int error = errno;
        char what[128];
        snprintf(what, sizeof what, "%s type %02x request %02x value %04x index %04x len %u",
            operation, type, request, value, index, len);
        failed_ioctl(what, error);
        return false;
    }
    bool alt(unsigned index, unsigned setting)
    {
        usb_alt_interface a{};
        a.uai_interface_index = (uint8_t)index;
        a.uai_alt_index = (uint8_t)setting;
        char what[64];
        snprintf(what, sizeof what, "set alt iface %u alt %u", index, setting);
        return io(USB_SET_ALTINTERFACE, &a, what);
    }
    void record_saved_selector(uint16_t index, uint8_t pin)
    {
        for (const auto& s : saved_selectors)
            if (s.index == index) return;
        saved_selectors.push_back({index, pin});
    }
    void restore_selectors(uint64_t deadline)
    {
        for (size_t n = saved_selectors.size(); n && fd >= 0 && !gone && now_ms() < deadline; n--) {
            auto s = saved_selectors[n - 1];
            uint8_t pin = s.pin;
            if (!control(fd, 0x21, 1, 0x0100, s.index, &pin, 1, deadline))
                saved_selectors.erase(saved_selectors.begin() + n - 1);
            else if (usb_audio_device_gone(errno)) gone = true;
        }
    }
    void record_saved_clock(uint16_t index, uint32_t rate)
    {
        for (const auto& c : saved_clocks) if (c.index == index) return;
        saved_clocks.push_back({index, rate});
    }
    void restore_clocks(uint64_t deadline)
    {
        for (size_t n = saved_clocks.size(); n && fd >= 0 && !gone && now_ms() < deadline; n--) {
            auto c = saved_clocks[n - 1];
            uint8_t rate[4]; put_le(rate, c.rate, 4);
            if (!control(fd, 0x21, 1, 0x0100, c.index, rate, 4, deadline))
                saved_clocks.erase(saved_clocks.begin() + n - 1);
            else if (usb_audio_device_gone(errno)) gone = true;
        }
    }
    bool try_clock_path(const uac_format& f, uint64_t deadline)
    {
        if (gone || stopping() || now_ms() >= deadline) return false;
        std::vector<SavedSelector> undo;
        uint16_t changed_clock = 0;
        uint32_t original_rate = 0;
        auto rollback = [&] {
            if (changed_clock) {
                uint8_t rate[4]; put_le(rate, original_rate, 4);
                if (gone || now_ms() >= deadline) record_saved_clock(changed_clock, original_rate);
                else if (control(fd, 0x21, 1, 0x0100, changed_clock, rate, 4, deadline)) {
                    record_saved_clock(changed_clock, original_rate);
                    if (usb_audio_device_gone(errno)) gone = true;
                }
            }
            while (!undo.empty()) {
                auto s = undo.back();
                undo.pop_back();
                if (gone || now_ms() >= deadline) { record_saved_selector(s.index, s.pin); continue; }
                uint8_t pin = s.pin;
                if (control(fd, 0x21, 1, 0x0100, s.index, &pin, 1, deadline)) {
                    if (usb_audio_device_gone(errno)) gone = true;
                    record_saved_selector(s.index, s.pin);
                }
            }
        };
        for (unsigned n = 0; n < f.selectors; n++) {
            uint16_t index = (uint16_t)(f.selector_id[n] << 8) | f.control_interface;
            uint8_t orig = 0;
            if (!ctl(0xa1, 1, 0x0100, index, &orig, 1, "clock selector GET_CUR", deadline)) { rollback(); return false; }
            if (orig != f.selector_pin[n]) {
                undo.push_back({index, orig});
                uint8_t pin = f.selector_pin[n];
                if (!ctl(0x21, 1, 0x0100, index, &pin, 1, "clock selector SET_CUR", deadline) ||
                    !ctl(0xa1, 1, 0x0100, index, &pin, 1, "clock selector GET_CUR", deadline) || pin != f.selector_pin[n]) {
                    rollback();
                    return false;
                }
            }
        }
        for (unsigned n = 0; n < f.multipliers; n++) {
            uint16_t index = (uint16_t)(f.multiplier_id[n] << 8) | f.control_interface;
            uint8_t numerator[2]{}, denominator[2]{};
            if (!ctl(0xa1, 1, 0x0100, index, numerator, 2, "clock multiplier numerator GET_CUR", deadline) ||
                !ctl(0xa1, 1, 0x0200, index, denominator, 2, "clock multiplier denominator GET_CUR", deadline) ||
                !uac_le16(numerator) || uac_le16(numerator) != uac_le16(denominator)) {
                rollback();
                return false;
            }
        }
        uint16_t index = (uint16_t)(f.clock_source << 8) | f.control_interface;
        uint8_t range[2 + 12 * 64]{};
        if (!ctl(0xa1, 2, 0x0100, index, range, 2, "clock GET_RANGE count", deadline)) { rollback(); return false; }
        unsigned n = uac_le16(range);
        if (!n || n > 64 || !ctl(0xa1, 2, 0x0100, index, range, (uint16_t)(2 + 12*n), "clock GET_RANGE", deadline) ||
            uac_le16(range) != n) {
            rollback();
            return false;
        }
        bool supported = false;
        for (unsigned i = 0; i < n; i++) {
            const uint8_t *p = range + 2 + 12*i;
            uint32_t min = uac_le(p, 4), max = uac_le(p+4, 4), step = uac_le(p+8, 4);
            supported |= min <= VAU_RATE && max >= VAU_RATE && (!step || (VAU_RATE-min) % step == 0);
        }
        if (!supported) {
            LOG("USB audio %s: clock %u has no 48000 Hz range", device.name, f.clock_source);
            rollback();
            return false;
        }
        uint8_t rate[4]{};
        if (!ctl(0xa1, 1, 0x0100, index, rate, 4, "clock rate GET_CUR", deadline)) { rollback(); return false; }
        original_rate = uac_le(rate, 4);
        // Only a declared read-only clock skips SET_CUR; devices that declare no
        // access bits were always tried and verified (working DACs rely on it).
        if ((f.clock_controls & 3) != 1 && original_rate != VAU_RATE) {
            changed_clock = index; // Save before SET_CUR: even a failed request may change hardware.
            put_le(rate, VAU_RATE, 4);
            if (!ctl(0x21, 1, 0x0100, index, rate, 4, "clock rate SET_CUR", deadline)) { rollback(); return false; }
        }
        if (!ctl(0xa1, 1, 0x0100, index, rate, 4, "clock rate GET_CUR", deadline) || uac_le(rate, 4) != VAU_RATE) {
            rollback();
            return false;
        }
        if (changed_clock) record_saved_clock(index, original_rate);
        for (const auto& s : undo) record_saved_selector(s.index, s.pin);
        return true;
    }
    bool clock_rate(uac_format& f)
    {
        struct Context { Stream *self; uint64_t deadline; };
        Context ctx{this, now_ms() + 2000};
        auto accept = [](const struct uac_format *candidate, void *raw) -> int {
            auto *c = static_cast<Context *>(raw);
            return c->self->try_clock_path(*candidate, c->deadline) ? 1 : 0;
        };
        if (identity.descriptors.empty()) return try_clock_path(f, ctx.deadline);
        return uac_clock_select(identity.descriptors.data(), identity.descriptors.size(), &f, accept, &ctx) != 0;
    }
    bool endpoint_rate(const uac_format& f)
    {
        // A fixed 48 kHz endpoint with no frequency control needs no request
        // (an unsupported SET_CUR can STALL with EIO, indistinguishable from unplug).
        if (f.fixed_48000 && !f.frequency_control) return true;
        uint8_t rate[3]; put_le(rate, VAU_RATE, 3);
        if (!control(fd, 0x22, 1, 0x0100, f.endpoint, rate, 3, now_ms() + 1000)) return true;
        int error = errno;
        failed_ioctl("endpoint rate SET_CUR", error);
        return false;
    }

    void prepare(unsigned i, bool silence)
    {
        Slot& s = slots[i];
        if (i < USB_AUDIO_TRANSFERS && !silence) fill_output(s);
        for (unsigned p = 0; p < s.packets; p++) {
            s.pointers[p] = s.buffer[p];
            s.lengths[p] = s.packet_bytes;
            if (silence) memset(s.buffer[p], 0, s.packet_bytes);
        }
        endpoints[i] = {};
        endpoints[i].ppBuffer = s.pointers;
        endpoints[i].pLength = s.lengths;
        endpoints[i].nFrames = s.packets;
        endpoints[i].timeout = 250;
        endpoints[i].flags = USB_FS_FLAG_SINGLE_SHORT_OK | USB_FS_FLAG_MULTI_SHORT_OK;
    }
    bool start(unsigned i)
    {
        Slot& s = slots[i];
        usb_fs_start request{}; request.ep_index = (uint8_t)i;
        s.submitted = now_ms();
        if (!io(USB_FS_START, &request, "USB_FS_START")) return false;
        unsigned input = i >= USB_AUDIO_TRANSFERS;
        scheduled[input] = std::max(scheduled[input], now_us()) + 8000;
        s.refill_due = scheduled[input];
        s.busy = true;
        return true;
    }
    bool submit(unsigned i, bool silence)
    {
        uint64_t due = slots[i].refill_due;
        prepare(i, silence);
        if (!start(i)) return false;
        // Count freshly prepared OUT buffers only, after successful queueing.
        if (i < USB_AUDIO_TRANSFERS && (volume_fallback_pending & (1u << i))) {
            volume_fallback_pending &= ~(1u << i);
            if (!volume_fallback_pending) finish_volume_fallback();
        }
        uint64_t now = now_us();
        if (i < USB_AUDIO_TRANSFERS && now > due)
            counts.refill_us = std::max(counts.refill_us, now - due);
        return true;
    }
    bool measure_speed()
    {
        uint64_t began[kSlots]{};
        unsigned pending = 0;
        // Run IN with OUT even during timing: starting capture late stalled hardware.
        for (unsigned i = 0; i < kSlots; i++) {
            Slot& s = slots[i];
            if (!s.format) continue;
            s.packets = USB_AUDIO_PACKETS;
            s.packet_bytes = s.format->packet_capacity;
            prepare(i, true);
        }
        // Prefer an unambiguous (interval 1..3) direction for timing when available.
        unsigned timing_base = formats.playback.present ? 0u : USB_AUDIO_TRANSFERS;
        if (formats.playback.present && formats.capture.present &&
            formats.playback.interval == 4 && formats.capture.interval >= 1 && formats.capture.interval <= 3)
            timing_base = USB_AUDIO_TRANSFERS;
        // Only two transfers per direction for timing: four 64-packet FS probe
        // transfers would take 256 ms, exceeding the 250 ms transfer timeout.
        for (unsigned n = 0; n < 2; n++)
            for (unsigned i : {n, n + USB_AUDIO_TRANSFERS}) {
                if (!slots[i].format) continue;
                began[i] = now_us();
                if (!start(i)) return false;
                pending |= 1u << i;
            }
        uint64_t first_done = 0, first_us = 0;
        uint64_t deadline = now_ms() + 500;
        while (pending && !stopping() && now_ms() < deadline) {
            usb_fs_complete c{};
            if (ioctl(fd, USB_FS_COMPLETE, &c)) {
                int error = errno;
                if (error != EBUSY && error != EINTR) { failed_ioctl("measure USB_FS_COMPLETE", error); return false; }
                usleep(100);
                continue;
            }
            unsigned i = c.ep_index;
            if (i >= kSlots || !(pending & (1u << i)) || endpoints[i].status || endpoints[i].aFrames != USB_AUDIO_PACKETS)
                return false;
            Slot& s = slots[i];
            for (unsigned p = 0; p < s.packets; p++)
                if (s.lengths[p] > s.packet_bytes || (i < USB_AUDIO_TRANSFERS && s.lengths[p] != s.packet_bytes)) return false;
            pending &= ~(1u << i);
            s.busy = false;
            uint64_t completed = now_us();
            if (i == timing_base) {
                first_done = completed;
                first_us = completed - began[i];
            } else if (i == timing_base + 1 && first_done && completed >= first_done) {
                uint64_t second_us = completed - first_done;
                speed = usb_audio_confirm_speed(s.format, first_us, second_us, s.packets);
                LOG("USB audio %s: measured %u packets in %llu/%llu us: %s speed", device.name, s.packets,
                    (unsigned long long)first_us, (unsigned long long)second_us, speed_name(speed));
            }
        }
        return !pending && !g_stop && speed != USB_AUDIO_UNKNOWN;
    }
    bool feeds(bool input)
    {
        // A PS5-held lease stays physically open when a controller/app route is
        // selected. Its output must be silent and its capture discarded.
        if (call_scoped && !(input ? vau_ext_selected_in(VAU_EXT_USB) : vau_ext_selected_out(VAU_EXT_USB))) return false;
        auto c = choices_now();
        int vid = input ? c.in_vid : c.out_vid, pid = input ? c.in_pid : c.out_pid;
        return (input ? feed_in : feed_out) &&
            (!(vid || pid) || usb_audio_matches(vid, pid, device.vid, device.pid));
    }
    void fill_output(Slot& s)
    {
        float *game = game_buf;
        int16_t *call = call_buf;
        const unsigned frames = s.geometry.samples * s.packets;
        if (!feeds(false) || !vau_ext_selected_out(VAU_EXT_USB)) {
            if (output_active) {
                output_active = false;
                game_state = {};
                mixer.reset();
            }
            for (unsigned p = 0; p < s.packets; p++) memset(s.buffer[p], 0, s.packet_bytes);
            return; // Input-only or not-the-Output device: exact digital silence, no game read.
        }
        bool reselected = !output_active;
        output_active = true;
        apply_volume();
        memset(game, 0, frames * 2 * sizeof *game);
        memset(call, 0, frames * 2 * sizeof *call);
        int stale_gap = 0;
        if (reselected) {
            game_state = {};
            mixer.reset();
            if (game_id >= 0) ga_read2(game_id, nullptr, 0, USB_AUDIO_STALE_MS, &stale_gap);
        }
        int gap = 0;
        unsigned queued = ga_queued_frames(game_id, &gap);
        gap |= stale_gap;
        counts.queue_min = std::min(counts.queue_min, queued);
        counts.queue_max = std::max(counts.queue_max, queued);
        unsigned got = 0;
        bool ready = usb_audio_game_begin(&game_state, queued, gap);
        if (!ready) counts.primed += frames;
        unsigned trim = usb_audio_game_trim(&game_state, queued, frames);
        while (trim) {
            int n = ga_read2(game_id, game, std::min(trim, frames) * 8, 0, nullptr);
            if (n <= 0) break;
            usb_audio_game_trim_save(&game_state, game, (unsigned)n / 8);
            counts.trimmed += (unsigned)n / 8;
            trim -= (unsigned)n / 8;
        }
        while (ready && got < frames) {
            int discontinuity = 0;
            int n = game_id >= 0 ? ga_read2(game_id, game + got * 2, (frames-got) * 8, 0, &discontinuity) : 0;
            if (n <= 0) break; // zero-filled game must never block or silence the call
            if (discontinuity) {
                game_state = {};
                if (got || !usb_audio_game_begin(&game_state, ga_queued_frames(game_id, nullptr) + (unsigned)n / 8, 0)) {
                    got = 0;
                    break;
                }
            }
            got += (unsigned)n / 8;
        }
        usb_audio_game_end(&game_state, game, frames, got);
        queued = ga_queued_frames(game_id, nullptr);
        counts.queue_min = std::min(counts.queue_min, queued);
        counts.queue_max = std::max(counts.queue_max, queued);
        counts.underruns += frames-got;
        if (feeds(false) && vau_ext_selected_out(VAU_EXT_USB) && voice_wanted()) {
            size_t call_frames = vau_ext_playback(VAU_EXT_USB, call, frames);
            counts.call += call_frames;
            mixer.process(game, call, frames, !call_frames);
        } else {
            mixer.reset();
            // Discard a previous call's tail while selected, matching Bluetooth.
            if (feeds(false) && vau_ext_selected_out(VAU_EXT_USB)) vau_ext_playback(VAU_EXT_USB, call, frames);
        }
        headset_volume_apply_float(&volume, game, frames, 2, hardware_volume ? (prefs_get("headset_volume") ? 10 : 0) : prefs_get("headset_volume"));
        for (unsigned n = 0; n < frames; n++)
            for (unsigned ch = 0; ch < s.format->channels; ch++) {
                double sample = s.format->channels == 1 ? ((double)game[2*n] + game[2*n+1]) * 0.5 : game[2*n+ch];
                double peak = fabs(sample);
                if (isfinite(peak)) {
                    counts.output_peak = std::max(counts.output_peak, peak);
                    if (peak > 1) counts.clipped++;
                }
            }
        for (unsigned p = 0; p < s.packets; p++)
            usb_audio_encode(s.buffer[p], game + p * s.geometry.samples * 2, s.geometry.samples, s.format, &random);
    }
    void receive(Slot& s)
    {
        // One hand-off per transfer (~8 ms), not per 125 us packet: vau_ext_mic takes a lock.
        int16_t *mono = mic_buf; // worst case 192 KB: kept off the worker's stack
        size_t total = 0;
        for (unsigned p = 0; p < s.packets; p++) {
            size_t frames = usb_audio_decode(mono + total, s.buffer[p], s.lengths[p], s.format);
            for (size_t n = 0; n < frames; n++) {
                int v = mono[total + n];
                counts.squares += (double)v * v;
                counts.peak = std::max(counts.peak, (unsigned)(v < 0 ? -v : v));
            }
            total += frames;
        }
        counts.mic_samples += total;
        if (total && feeds(true) && vau_ext_selected_in(VAU_EXT_USB) && voice_wanted()) vau_ext_mic(VAU_EXT_USB, mono, total);
    }
};

void publish(const std::vector<Device>& devices)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_status.clear();
    for (const Device& d : devices)
        if (usb_audio_inventory_visible(d.status.vid, d.status.pid)) g_status.push_back(d.status);
}
bool ugen_names(std::vector<std::string>& names)
{
    DIR *dir = opendir("/dev");
    if (!dir) return false;
    while (dirent *e = readdir(dir)) {
        unsigned bus, unit; int used = 0;
        if (sscanf(e->d_name, "ugen%u.%u%n", &bus, &unit, &used) == 2 && !e->d_name[used] && unit)
            names.push_back(std::string("/dev/") + e->d_name);
    }
    closedir(dir);
    std::sort(names.begin(), names.end());
    return true;
}
void *worker(void *)
{
    std::vector<std::string> previous;
    std::vector<Device> devices;
    struct Blocked { Device identity; bool observed, absent = false; };
    std::vector<Blocked> blocked; // Supervisor-only, as are devices/retry counters.
    struct Pending { std::string name; unsigned tries = 0; uint64_t retry_at = 0; };
    std::vector<Pending> pending;
    std::vector<std::pair<std::string, uint64_t>> first_seen;
    std::vector<std::unique_ptr<Stream>> streams;
    std::vector<Device> returned; // Retry/settle state survives handback node renames.
    auto find_stream = [&](const char *node) -> Stream * {
        for (auto& stream : streams)
            if (stream && !strcmp(stream->device.node, node)) return stream.get();
        return nullptr;
    };
    auto find_pending = [&](const std::string& name) {
        return std::find_if(pending.begin(), pending.end(), [&](const Pending& p) { return p.name == name; });
    };
    auto schedule_pending = [&](const std::string& name, uint64_t retry_at, bool count_busy) {
        auto it = find_pending(name);
        if (it == pending.end()) it = pending.insert(pending.end(), {name, 0u, retry_at});
        if (count_busy) {
            it->tries++;
            it->retry_at = now_ms() + usb_audio_busy_backoff_ms(it->tries);
        } else {
            it->retry_at = retry_at;
        }
    };
    auto clear_pending = [&](const std::string& name) {
        pending.erase(std::remove_if(pending.begin(), pending.end(),
            [&](const Pending& p) { return p.name == name; }), pending.end());
    };
    // Sole writer of VAU_EXT_USB class state: union all ready stream directions.
    // Release resets the engine's app-direction flags, so reset our cache too.
    bool acquired = false, app_speaker = false, app_mic = false;
    auto sync_owner = [&] {
        bool output = false, input = false;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            for (auto& stream : streams) if (stream->ready && !stream->stop) {
                output |= stream->requested_out && stream->actual_play;
                input |= stream->requested_in && stream->actual_record;
            }
        }
        if (!output && !input) {
            if (acquired) vau_ext_release(VAU_EXT_USB);
            acquired = app_speaker = app_mic = false;
            return;
        }
        if (app_speaker != !output) vau_ext_app_speaker(VAU_EXT_USB, !output);
        if (app_mic != !input) vau_ext_app_mic(VAU_EXT_USB, !input);
        app_speaker = !output;
        app_mic = !input;
        if (!acquired) vau_ext_acquire(VAU_EXT_USB);
        acquired = true;
    };
    uint64_t next_scan = now_ms() + 5000, next_policy = 0;
    // Wait for the foreground user's settings before acting on USB preferences.
    while (!g_stop && !prefs_loaded()) usleep(50000);
    int mode = -1, saved_vid = -1, saved_pid = -1;
    usb_audio_choices choices{-1, -1, -1, -1};
    auto retains_manual = [&](const Stream *stream) {
        return stream && stream->retains_manual(mode, saved_vid, saved_pid);
    };
    auto select_devices = [&](uint64_t now, size_t picked[2]) {
        std::vector<usb_audio_selection_candidate> candidates;
        for (Device& d : devices) {
            // Discovery may advertise HS playback that measured FS geometry rejects.
            if (Stream *stream = find_stream(d.status.node)) {
                std::lock_guard<std::mutex> lock(g_mutex);
                if (stream->ready) {
                    d.measured = true;
                    d.status.can_play = stream->actual_play;
                    d.status.can_record = stream->actual_record;
                }
            }
            candidates.push_back({d.status.vid, d.status.pid, d.status.eligible && !d.exhausted &&
                (d.status.active || usb_audio_retry_available(d.retries, d.retry_at, now)) && lease_action(d, mode, saved_vid, saved_pid) != USB_AUDIO_RELEASE,
                d.status.can_play, d.status.can_record});
        }
        usb_audio_select(mode, saved_vid, saved_pid, &choices, candidates.data(), candidates.size(), picked);
    };
    auto stop_stream = [&](Stream *stream, Device& d) {
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            stream->stop = true;
            stream->requested_out = stream->requested_in = false;
        }
        d.status.active = d.status.active_out = d.status.active_in = 0;
        if (d.kernel > 0) snprintf(d.status.reason, sizeof d.status.reason, "Returning to PS5");
    };
    auto reconcile_streams = [&](const size_t picked[2]) {
        for (auto& stream : streams) {
            for (size_t i = 0; i < devices.size(); i++) {
                Device& d = devices[i];
                if (strcmp(d.status.node, stream->device.node)) continue;
                bool output = picked[0] == i, input = picked[1] == i;
                // Directional picks authorize a manual take, but changing those
                // picks does not revoke it. Settings mode/saved-device still can.
                bool retained_manual = retains_manual(stream.get());
                auto action = lease_action(d, mode, saved_vid, saved_pid, retained_manual);
                if (!usb_audio_keep_open(output || input, d.kernel > 0, voice_wanted(), action))
                    stop_stream(stream.get(), d);
                else {
                    std::lock_guard<std::mutex> lock(g_mutex);
                    if (!stream->stop) {
                        stream->requested_out = output;
                        stream->requested_in = input;
                        d.status.active_out = output;
                        d.status.active_in = input;
                    }
                }
                break;
            }
        }
    };
    auto reap_streams = [&] {
        for (auto it = streams.begin(); it != streams.end();) {
            Stream& stream = **it;
            bool done;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                done = stream.done;
            }
            if (!done) { ++it; continue; }
            pthread_join(stream.thread, nullptr);
            if (stream.gone) {
                // Removal ends the connection, not a failed handback or recovery.
                // Forget identity-based lockouts too, even if a node was reused.
                devices.erase(std::remove_if(devices.begin(), devices.end(), [&](const Device& d) {
                    return !strcmp(d.status.node, stream.device.node);
                }), devices.end());
                returned.erase(std::remove_if(returned.begin(), returned.end(), [&](const Device& d) {
                    return possibly_same_identity(stream.identity, d);
                }), returned.end());
                blocked.erase(std::remove_if(blocked.begin(), blocked.end(), [&](const Blocked& b) {
                    return possibly_same_identity(stream.identity, b.identity);
                }), blocked.end());
                first_seen.erase(std::remove_if(first_seen.begin(), first_seen.end(), [&](const auto& f) {
                    return f.first == stream.device.node;
                }), first_seen.end());
                clear_pending(stream.device.node);
            } else for (Device& d : devices) {
                if (strcmp(d.status.node, stream.device.node)) continue;
                if (stream.failed) d.exhausted = !usb_audio_retry(&d.retries);
                unsigned retries = d.retries;
                bool exhausted = d.exhausted;
                bool measured = d.measured && same_identity(d, stream.identity) &&
                    d.plugtime == stream.identity.plugtime && d.descriptors == stream.identity.descriptors;
                int can_play = d.status.can_play, can_record = d.status.can_record;
                if (stream.leased) {
                    d = stream.identity;
                    d.measured = measured;
                    if (measured) { d.status.can_play = can_play; d.status.can_record = can_record; }
                    d.retries = retries;
                    d.exhausted |= exhausted;
                    d.retry_at = stream.closed_at + USB_AUDIO_SETTLE_MS;
                    returned.erase(std::remove_if(returned.begin(), returned.end(),
                        [&](const Device& old) { return possibly_same_identity(old, d); }), returned.end());
                    returned.push_back(d);
                    if (d.handback_failed) blocked.push_back({d, stream.handback_seen});
                } else if (stream.failed) d.retry_at = stream.closed_at + 1000;
                d.status.active = d.status.active_out = d.status.active_in = 0;
                d.status.eligible = !*policy_reason(d, prefs_get("usb_headset"),
                    prefs_get("usb_headset_vid"), prefs_get("usb_headset_pid")) && !d.handback_failed;
                if (stream.failed) {
                    snprintf(d.status.reason, sizeof d.status.reason, "%s", d.handback_failed ? "Replug to use again" :
                        d.exhausted ? "recovery exhausted; replug or choose again" : "reopening after settle / retry");
                    LOG("USB audio %s: %s (%u/3)", d.status.name, d.status.reason, d.retries);
                }
                break;
            }
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                g_nodes.erase(std::remove_if(g_nodes.begin(), g_nodes.end(),
                    [&](const auto& entry) { return entry.second == &stream; }), g_nodes.end());
            }
            it = streams.erase(it);
            // Handback can rename a node. Reconcile discovery and policy immediately.
            previous.clear();
            next_scan = next_policy = 0;
        }
    };
    while (!g_stop) {
        reap_streams();
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            for (auto& stream : streams)
                for (Device& d : devices) if (!strcmp(d.status.node, stream->device.node)) {
                    d.kernel = stream->kernel;
                    d.status.kernel_driver_attached = d.kernel > 0;
                }
        }
        uint64_t now = now_ms();
        if (now >= next_scan) {
            next_scan = now + 1000;
            std::vector<std::string> names;
            // Scan changed nodes and due retries without reopening idle devices every second.
            if (ugen_names(names)) {
                const bool nodes_changed = names != previous;
                const bool retry_due = std::any_of(pending.begin(), pending.end(), [&](const Pending& p) {
                    return now >= p.retry_at && std::binary_search(names.begin(), names.end(), p.name);
                });
                if (nodes_changed || retry_due) {
                    if (nodes_changed) {
                        for (auto& stream : streams)
                            if (stream && !std::binary_search(names.begin(), names.end(), std::string(stream->device.node))) {
                                {
                                    std::lock_guard<std::mutex> lock(g_mutex);
                                    // Only re-enumeration during handback can legitimately remove/rename the node.
                                    if (!stream->handback_enumerating) stream->gone = true;
                                }
                                for (Device& d : devices)
                                    if (!strcmp(d.status.node, stream->device.node)) { stop_stream(stream.get(), d); break; }
                            }
                        for (Device& old : returned)
                            if (!std::binary_search(names.begin(), names.end(), std::string(old.status.node))) old.absent = true;
                        for (auto& b : blocked)
                            if (b.observed && !std::binary_search(names.begin(), names.end(), std::string(b.identity.status.node)))
                                b.absent = true;
                        devices.erase(std::remove_if(devices.begin(), devices.end(), [&](const Device& d) {
                            return !find_stream(d.status.node) &&
                                !std::binary_search(names.begin(), names.end(), std::string(d.status.node));
                        }), devices.end());
                    }
                    for (const std::string& name : names) {
                        if (find_stream(name.c_str())) { clear_pending(name); continue; }
                        auto existing = std::find_if(devices.begin(), devices.end(),
                            [&](const Device& d) { return name == d.status.node; });
                        auto pend = find_pending(name);
                        const bool due = pend != pending.end() && now >= pend->retry_at;
                        if (!nodes_changed) {
                            if (!due) continue;
                        } else if (existing == devices.end()) {
                            if (std::binary_search(previous.begin(), previous.end(), name)) {
                                if (!due) continue;
                            } else {
                                auto seen = std::find_if(first_seen.begin(), first_seen.end(),
                                                         [&](const auto& f) { return f.first == name; });
                                if (seen == first_seen.end()) seen = first_seen.insert(first_seen.end(), {name, now});
                                if (now - seen->second < 2000) {
                                    schedule_pending(name, seen->second + 2000, false);
                                    continue;
                                }
                            }
                        }
                        Device d;
                        bool busy = false;
                        const Device *known = !nodes_changed && existing != devices.end() &&
                            (existing->exhausted || existing->handback_failed) ? &*existing : nullptr;
                        if (inspect(name, d, busy, known)) {
                            // A reset can expose a new node before its pump reserves it.
                            // Do not retake that device until handback results are joined.
                            // Use supervisor-owned identity, never the pump's mutable copy.
                            if (std::any_of(devices.begin(), devices.end(), [&](const Device& live) {
                                Stream *stream = find_stream(live.status.node);
                                if (!stream || !possibly_same_identity(live, d)) return false;
                                std::lock_guard<std::mutex> lock(g_mutex);
                                return stream->closing;
                            })) {
                                schedule_pending(name, now + 1000, false);
                                continue;
                            }
                            clear_pending(name);
                            // Refresh idle audio nodes too: same-name replug otherwise goes unseen.
                            if (existing != devices.end() && same_identity(*existing, d) &&
                                (!existing->plugtime || !d.plugtime || existing->plugtime == d.plugtime)) {
                                if (existing->measured && existing->plugtime == d.plugtime &&
                                    existing->descriptors == d.descriptors) {
                                    d.measured = true;
                                    d.status.can_play = existing->status.can_play;
                                    d.status.can_record = existing->status.can_record;
                                }
                                d.retries = existing->retries;
                                d.retry_at = existing->retry_at;
                                d.exhausted = existing->exhausted;
                                snprintf(d.status.reason, sizeof d.status.reason, "%s", existing->status.reason);
                            }
                            auto prior = std::find_if(returned.begin(), returned.end(),
                                [&](const Device& old) { return possibly_same_identity(old, d); });
                            if (prior != returned.end()) {
                                if ((prior->plugtime && d.plugtime && prior->plugtime != d.plugtime) ||
                                    (!prior->plugtime && prior->absent)) returned.erase(prior);
                                else {
                                    d.retries = prior->retries;
                                    d.retry_at = prior->retry_at;
                                    d.exhausted = prior->exhausted;
                                }
                            }
                            auto block = std::find_if(blocked.begin(), blocked.end(),
                                [&](const Blocked& b) { return possibly_same_identity(b.identity, d); });
                            if (block != blocked.end()) {
                                if (block->observed && ((block->identity.plugtime && d.plugtime &&
                                    block->identity.plugtime != d.plugtime) ||
                                    (!block->identity.plugtime && block->absent))) {
                                    blocked.erase(block); // Observed a new connection after handback settled.
                                    d.exhausted = false;
                                    d.retries = 0;
                                    d.retry_at = 0;
                                } else {
                                    // If reset never returned within 6 s, its first late return is
                                    // still blocked. Require a subsequent unplug/replug.
                                    snprintf(block->identity.status.node, sizeof block->identity.status.node, "%s", d.status.node);
                                    if (d.plugtime) block->identity.plugtime = d.plugtime;
                                    block->observed = true;
                                    d.handback_failed = d.exhausted = true;
                                    snprintf(d.status.reason, sizeof d.status.reason, "Replug to use again");
                                }
                            }
                            if (d.exhausted || d.handback_failed) schedule_pending(name, now + 30000, false);
                            if (existing == devices.end()) devices.push_back(d);
                            else *existing = d;
                            next_policy = 0;
                        } else if (busy && existing != devices.end() && (existing->exhausted || existing->handback_failed)) {
                            schedule_pending(name, now + 30000, false);
                        } else if (busy) {
                            schedule_pending(name, now, true);
                        } else if (!busy) {
                            clear_pending(name);
                            if (existing != devices.end()) devices.erase(existing);
                        }
                    }
                    pending.erase(std::remove_if(pending.begin(), pending.end(), [&](const Pending& p) {
                        return !std::binary_search(names.begin(), names.end(), p.name);
                    }), pending.end());
                    first_seen.erase(std::remove_if(first_seen.begin(), first_seen.end(), [&](const auto& f) {
                        return !std::binary_search(names.begin(), names.end(), f.first);
                    }), first_seen.end());
                    previous = std::move(names);
                    publish(devices);
                }
            }
        }
        if (now >= next_policy) {
            next_policy = now + 500;
            int next_mode = prefs_get("usb_headset"), next_vid = prefs_get("usb_headset_vid"),
                next_pid = prefs_get("usb_headset_pid");
            auto next_choices = choices_now();
            bool changed = mode != next_mode || saved_vid != next_vid || saved_pid != next_pid ||
                memcmp(&choices, &next_choices, sizeof choices);
            mode = next_mode; saved_vid = next_vid; saved_pid = next_pid; choices = next_choices;
            if (changed)
                for (Device& d : returned) if (!d.handback_failed) { d.retries = 0; d.exhausted = false; }
            for (Device& d : devices) {
                const char *reason = policy_reason(d, mode, saved_vid, saved_pid,
                    retains_manual(find_stream(d.status.node)));
                d.status.eligible = !*reason && !d.handback_failed;
                // A new choice resets failures, but never bypasses the 10 s handback settle time.
                if (changed && !d.handback_failed) {
                    d.retries = 0; d.exhausted = false; clear_pending(d.status.node);
                }
                if (d.handback_failed) reason = "Replug to use again";
                else if (d.exhausted) reason = "recovery exhausted; replug or choose again";
                else if (d.status.active) reason = "In use";
                else if (d.retry_at > now) reason = "Settling after handback / retry";
                else if (d.status.eligible && d.kernel > 0) reason = "PS5 is using it; taken during calls";
                snprintf(d.status.reason, sizeof d.status.reason, "%s", reason);
            }
            size_t picked[2];
            select_devices(now, picked);
            reconcile_streams(picked);
            publish(devices);
        }
        size_t picked[2];
        select_devices(now_ms(), picked);
        reconcile_streams(picked);
        for (unsigned direction = 0; direction < 2; direction++) {
            if (picked[direction] >= devices.size()) continue;
            Device& d = devices[picked[direction]];
            if (find_stream(d.status.node)) continue;
            if (!usb_audio_can_open_stream(streams.size())) continue;
            auto stream = std::make_unique<Stream>();
            stream->device = d.status;
            stream->identity = d;
            stream->kernel = d.kernel;
            stream->lease_mode = mode;
            stream->lease_vid = saved_vid;
            stream->lease_pid = saved_pid;
            stream->requested_out = picked[0] == picked[direction];
            stream->requested_in = picked[1] == picked[direction];
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                if (std::any_of(g_nodes.begin(), g_nodes.end(),
                    [&](const auto& entry) { return entry.first == d.status.node; })) continue;
                g_nodes.push_back({d.status.node, stream.get()});
            }
            pthread_attr_t attr;
            int priority_error = pthread_attr_init(&attr);
            bool attr_ready = !priority_error;
            // PS5 uses smaller numbers for higher priority (normal 700).
            // Stay well below the highest user priority, 256.
            sched_param priority{600};
            if (!priority_error) priority_error = pthread_attr_setschedpolicy(&attr, SCHED_FIFO);
            if (!priority_error) priority_error = pthread_attr_setschedparam(&attr, &priority);
            if (!priority_error) priority_error = pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
            int rc = pthread_create(&stream->thread, priority_error ? nullptr : &attr, Stream::run, stream.get());
            if (rc && !priority_error) {
                priority_error = rc;
                rc = pthread_create(&stream->thread, nullptr, Stream::run, stream.get());
            }
            if (attr_ready) pthread_attr_destroy(&attr);
            if (rc) {
                LOG("USB audio %s: pump thread start failed %d", d.status.name, rc);
                std::lock_guard<std::mutex> lock(g_mutex);
                g_nodes.erase(std::remove_if(g_nodes.begin(), g_nodes.end(),
                    [&](const auto& entry) { return entry.second == stream.get(); }), g_nodes.end());
                d.retry_at = now_ms() + 1000;
                continue;
            }
            LOG("USB audio %s: pump SCHED_FIFO priority %d %s (rc %d)", d.status.name,
                priority.sched_priority, priority_error ? "unavailable; using default" : "enabled", priority_error);
            d.status.active = 1;
            d.status.active_out = stream->requested_out;
            d.status.active_in = stream->requested_in;
            streams.push_back(std::move(stream));
        }
        sync_owner();
        publish(devices);
#ifdef USB_HEADSET_TEST
        usb_headset_test_supervisor(pending, devices, streams, g_mutex);
#endif
        usleep(10000);
    }
    // Stop every pump first so handbacks run concurrently within the 14 s bound.
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (auto& stream : streams) stream->stop = true;
    }
    while (!streams.empty()) {
        reap_streams();
        sync_owner();
        if (!streams.empty()) usleep(1000);
    }
    sync_owner();
    for (Device& d : devices) d.status.active = d.status.active_out = d.status.active_in = 0;
    publish(devices);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_done = true;
    }
    g_finished.notify_all();
    return nullptr;
}

} // namespace

extern "C" void usb_headset_rescue(void)
{
    g_rescue.rescue();
}

extern "C" void usb_headset_init(void)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_started) return;
    pthread_t thread;
    int rc = pthread_create(&thread, nullptr, worker, nullptr);
    if (rc) { LOG("USB audio: worker start failed %d", rc); return; }
    g_started = true;
    pthread_detach(thread);
}
extern "C" void usb_headset_shutdown(void)
{
    g_stop = true;
    std::unique_lock<std::mutex> lock(g_mutex);
    if (g_started && !g_finished.wait_for(lock, std::chrono::seconds(14), [] { return g_done; }))
        LOG("USB audio: worker still stopping after 14 s");
}
extern "C" size_t usb_headset_devices(usb_headset_device *out, size_t capacity)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (out)
        for (size_t i = 0; i < std::min(capacity, g_status.size()); i++) out[i] = g_status[i];
    return g_status.size();
}
#endif // __PROSPERO__
