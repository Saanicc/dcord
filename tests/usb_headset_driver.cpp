// SPDX-License-Identifier: AGPL-3.0-or-later
// Host-side tests exercising src/usb_headset.cpp directly over fake FreeBSD ugen ioctls.
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <sched.h>
#include <string>
#include <sys/ioctl.h>
#include <thread>
#include <time.h>
#include <tuple>
#include <unistd.h>
#include <vector>

#include <dev/usb/usb.h>
#include <dev/usb/usb_ioctl.h>

extern "C" {
#include "game_audio.h"
#include "log.h"
#include "prefs.h"
#include "voice.h"
#include "voice_audio.h"
}

namespace fake {

std::atomic<uint64_t> now_us{1000000};
std::atomic<uint64_t> clock_ceiling_us{UINT64_MAX};
std::atomic<int> prefs_ready{1};
std::atomic<int> voice_active{0};
std::atomic<int> ext_sel_out{1};
std::atomic<int> ext_sel_in{1};
std::atomic<bool> ext_acquired{false};
std::atomic<unsigned> opendir_calls{0};
std::atomic<unsigned> empty_opendir_calls{0};
std::atomic<unsigned> post_empty_scan_sleeps{0};
std::atomic<unsigned> open_calls{0};
std::atomic<unsigned> do_request_calls{0};
std::atomic<unsigned> descriptor_calls{0}, plugtime_calls{0};
std::atomic<bool> seed_active_pending{false}, active_pending_seeded{false}, active_pending_cleared{false};
std::atomic<bool> watch_choice_reset{false}, choice_pending_cleared{false};
std::atomic<unsigned> fs_stop_calls{0};
std::atomic<unsigned> fs_close_calls{0};
std::atomic<unsigned> fs_uninit_calls{0};
std::atomic<unsigned> set_alt_calls{0};
std::atomic<unsigned> gone_dev_ioctls{0};
std::atomic<bool> check_mutex_unlocked_in_open{false};
std::atomic<bool> mutex_was_unlocked{false};
std::atomic<bool> pace_usleep{false};
std::mutex mu;
std::condition_variable cv;
std::mutex *driver_mutex = nullptr;

std::map<std::string, int> prefs;

struct FakeDev {
    std::string node;
    uint16_t vid = 0x0b0e, pid = 0x0e37, bcd_usb = 0x0200;
    uint32_t plugtime = 100;
    bool fail_plugtime = false;
    std::vector<uint8_t> config_desc;
    int busy_count = 0; // returns EBUSY this many times on open
    bool fail_open_permanently = false;
    int open_errno = EBUSY;
    std::map<int, bool> iface_active; // interface_index -> kernel driver attached
    uint64_t desc_delay_us = 0;
    // Feature unit state
    std::vector<uint8_t> product_string;
    std::vector<std::tuple<uint8_t, uint16_t, uint16_t>> controls;
    bool has_fu = false;
    uint8_t fu_id = 2;
    uint8_t fu_mute = 0;
    int16_t fu_vol[3] = {0, 0, 0};
    int16_t fu_min = -48 * 256, fu_max = 0, fu_res = 256;
    int fail_fu_set_ch = -1; // channel to fail SET_CUR with EIO
    bool fail_fu_set_once = false;
    unsigned fu_set_attempts[3]{};
    unsigned fu_mute_attempts = 0;
    bool fail_fu_mute_once = false;
    // UAC2 clock state
    std::map<uint8_t, uint8_t> selector_pin; // selector_id -> current pin
    std::map<uint8_t, uint32_t> clock_rate_hz; // clock_source_id -> single supported rate
    std::map<uint8_t, uint32_t> clock_current_hz;
    bool fail_clock_verify_once = false;
    unsigned clock_set_attempts = 0;
    // Streaming / transfer state
    unsigned fs_init_calls = 0, timing_transfers = 0;
    bool freeze_clock_on_fs_init = false;
    usb_fs_endpoint *endpoints = nullptr;
    uint8_t ep_max = 0;
    std::vector<unsigned> started_eps;
    std::vector<uint64_t> complete_delays_us;
    size_t complete_idx = 0;
    std::vector<std::pair<uint8_t, uint8_t>> set_alts;
    // Handback / teardown hooks
    std::function<void(FakeDev&)> on_probe_desc;
    std::function<void(FakeDev&, int)> on_iface_active_query;
    std::function<void()> on_fs_stop;
    std::function<void()> on_device_enumerate;
    unsigned open_attempts = 0;
};

struct OpenFd {
    std::string node;
    bool open = false;
};

std::map<std::string, FakeDev> devs;
std::map<int, OpenFd> fds;
int next_fd = 100;

// GameAudio fake state
struct GaCall {
    unsigned max_bytes;
    unsigned stale_ms;
    bool had_disc_ptr;
};
uint64_t ga_release_delay_us = 0;
unsigned ga_queued = 0;
float ga_sample = 0;
int ga_gap = 0;
unsigned ga_stale_frames = 0;
std::vector<GaCall> ga_calls;

struct FakeDir {
    std::vector<std::string> entries;
    size_t idx = 0;
    dirent cur{};
};

void reset()
{
    std::lock_guard<std::mutex> lock(mu);
    now_us = 1000000;
    clock_ceiling_us = UINT64_MAX;
    prefs_ready = 1;
    voice_active = 0;
    ext_sel_out = 1;
    ext_sel_in = 1;
    ext_acquired = false;
    opendir_calls = 0;
    empty_opendir_calls = 0;
    post_empty_scan_sleeps = 0;
    open_calls = 0;
    do_request_calls = 0;
    descriptor_calls = plugtime_calls = 0;
    seed_active_pending = active_pending_seeded = active_pending_cleared = false;
    watch_choice_reset = choice_pending_cleared = false;
    fs_stop_calls = 0;
    fs_close_calls = 0;
    fs_uninit_calls = 0;
    set_alt_calls = 0;
    gone_dev_ioctls = 0;
    check_mutex_unlocked_in_open = false;
    mutex_was_unlocked = false;
    pace_usleep = false;
    prefs.clear();
    prefs["headset_volume"] = 8;
    devs.clear();
    fds.clear();
    next_fd = 100;
    ga_release_delay_us = 0;
    ga_queued = 0;
    ga_sample = 0;
    ga_gap = 0;
    ga_stale_frames = 0;
    ga_calls.clear();
}

} // namespace fake

extern "C" {

void log_printf(const char *, ...) {}
int prefs_loaded(void) { return fake::prefs_ready.load(); }
int prefs_get(const char *key)
{
    std::lock_guard<std::mutex> lock(fake::mu);
    auto it = fake::prefs.find(key ? key : "");
    return it == fake::prefs.end() ? 0 : it->second;
}
int voice_wanted(void) { return fake::voice_active.load(); }
int vau_ext_acquire(vau_ext_owner)
{
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::ext_acquired = true;
    }
    fake::cv.notify_all();
    return 1;
}
void vau_ext_release(vau_ext_owner) {}
void vau_ext_app_speaker(vau_ext_owner, int) {}
void vau_ext_app_mic(vau_ext_owner, int) {}
int vau_ext_selected_out(vau_ext_owner) { return fake::ext_sel_out.load(); }
int vau_ext_selected_in(vau_ext_owner) { return fake::ext_sel_in.load(); }
size_t vau_ext_playback(vau_ext_owner, int16_t *, size_t) { return 0; }
void vau_ext_mic(vau_ext_owner, const int16_t *, size_t) {}

int ga_acquire_headset(void) { return 0; }
void ga_release(int)
{
    uint64_t delay = 0;
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        delay = fake::ga_release_delay_us;
    }
    if (delay) fake::now_us.fetch_add(delay);
}
unsigned ga_queued_frames(int, int *discontinuity)
{
    std::lock_guard<std::mutex> lock(fake::mu);
    if (discontinuity) *discontinuity = fake::ga_gap;
    return fake::ga_queued;
}
int ga_read2(int, float *pcm, unsigned max_bytes, unsigned stale_ms, int *discontinuity)
{
    std::lock_guard<std::mutex> lock(fake::mu);
    fake::ga_calls.push_back({max_bytes, stale_ms, discontinuity != nullptr});
    if (stale_ms > 0 && fake::ga_stale_frames > 0) {
        unsigned drop = std::min(fake::ga_stale_frames, fake::ga_queued);
        fake::ga_queued -= drop;
        fake::ga_stale_frames = 0;
        fake::ga_gap = 1;
    }
    if (discontinuity) {
        *discontinuity = fake::ga_gap;
        fake::ga_gap = 0;
    }
    if (max_bytes == 0 || fake::ga_queued == 0) return 0;
    unsigned take = std::min(fake::ga_queued, max_bytes / 8);
    if (pcm && take) std::fill(pcm, pcm + take * 2, fake::ga_sample);
    fake::ga_queued -= take;
    return static_cast<int>(take * 8);
}

} // extern "C"

static int fake_clock_gettime(clockid_t, struct timespec *tp)
{
    uint64_t us = fake::now_us.load();
    tp->tv_sec = static_cast<time_t>(us / 1000000u);
    tp->tv_nsec = static_cast<long>((us % 1000000u) * 1000u);
    return 0;
}

static int fake_usleep(useconds_t us)
{
    uint64_t ceiling = fake::clock_ceiling_us.load();
    uint64_t cur = fake::now_us.load();
    uint64_t step = static_cast<uint64_t>(us);
    while (cur < ceiling) {
        uint64_t next = (ceiling - cur <= step) ? ceiling : (cur + step);
        if (fake::now_us.compare_exchange_weak(cur, next)) break;
    }
    unsigned empty_scans = fake::empty_opendir_calls.load();
    if (empty_scans > fake::post_empty_scan_sleeps.load()) {
        {
            std::lock_guard<std::mutex> lock(fake::mu);
            if (empty_scans > fake::post_empty_scan_sleeps.load())
                fake::post_empty_scan_sleeps.store(empty_scans);
        }
        fake::cv.notify_all();
    }
    if (fake::pace_usleep.load())
        std::this_thread::sleep_for(std::chrono::microseconds(50));
    else
        std::this_thread::yield();
    return 0;
}

static DIR *fake_opendir(const char *)
{
    fake::opendir_calls.fetch_add(1);
    auto *d = new fake::FakeDir();
    std::lock_guard<std::mutex> lock(fake::mu);
    for (const auto& kv : fake::devs) {
        const std::string& path = kv.first;
        auto slash = path.rfind('/');
        d->entries.push_back(slash == std::string::npos ? path : path.substr(slash + 1));
    }
    if (d->entries.empty()) fake::empty_opendir_calls.fetch_add(1);
    return reinterpret_cast<DIR *>(d);
}

static struct dirent *fake_readdir(DIR *dir)
{
    auto *d = reinterpret_cast<fake::FakeDir *>(dir);
    if (d->idx >= d->entries.size()) return nullptr;
    std::memset(&d->cur, 0, sizeof d->cur);
    std::snprintf(d->cur.d_name, sizeof d->cur.d_name, "%s", d->entries[d->idx++].c_str());
    return &d->cur;
}

static int fake_closedir(DIR *dir)
{
    delete reinterpret_cast<fake::FakeDir *>(dir);
    return 0;
}

static int fake_open(const char *path, int, ...)
{
    fake::open_calls.fetch_add(1);
    if (fake::check_mutex_unlocked_in_open.load() && fake::driver_mutex) {
        std::unique_lock<std::mutex> probe(*fake::driver_mutex, std::try_to_lock);
        fake::mutex_was_unlocked.store(probe.owns_lock());
    }
    std::lock_guard<std::mutex> lock(fake::mu);
    auto it = fake::devs.find(path ? path : "");
    if (it == fake::devs.end()) { errno = ENOENT; return -1; }
    it->second.open_attempts++;
    if (it->second.fail_open_permanently) { errno = it->second.open_errno; return -1; }
    if (it->second.busy_count > 0) {
        it->second.busy_count--;
        errno = EBUSY;
        return -1;
    }
    int fd = fake::next_fd++;
    fake::fds[fd] = {it->first, true};
    return fd;
}

static int fake_close(int fd)
{
    std::lock_guard<std::mutex> lock(fake::mu);
    fake::fds.erase(fd);
    return 0;
}

static int fake_ioctl(int fd, unsigned long req, ...)
{
    va_list ap;
    va_start(ap, req);
    void *arg = va_arg(ap, void *);
    va_end(ap);

    std::unique_lock<std::mutex> lock(fake::mu);
    auto fit = fake::fds.find(fd);
    if (fit == fake::fds.end()) { errno = EBADF; return -1; }
    auto dit = fake::devs.find(fit->second.node);
    if (dit == fake::devs.end()) {
        fake::gone_dev_ioctls.fetch_add(1);
        errno = ENXIO;
        return -1;
    }
    fake::FakeDev& dev = dit->second;

    if (req == USB_GET_DEVICE_DESC) {
        fake::descriptor_calls.fetch_add(1);
        if (dev.on_probe_desc) dev.on_probe_desc(dev);
        if (dev.desc_delay_us) fake::now_us.fetch_add(dev.desc_delay_us);
        auto *id = static_cast<usb_device_descriptor *>(arg);
        std::memset(id, 0, sizeof *id);
        USETW(id->bcdUSB, dev.bcd_usb);
        USETW(id->idVendor, dev.vid);
        USETW(id->idProduct, dev.pid);
        return 0;
    }
    if (req == USB_GET_CONFIG) {
        *static_cast<int *>(arg) = 0;
        return 0;
    }
    if (req == USB_GET_FULL_DESC) {
        auto *gd = static_cast<usb_gen_descriptor *>(arg);
        if (dev.config_desc.size() > gd->ugd_maxlen) { errno = ENOMEM; return -1; }
        std::memcpy(gd->ugd_data, dev.config_desc.data(), dev.config_desc.size());
        gd->ugd_actlen = static_cast<uint16_t>(dev.config_desc.size());
        return 0;
    }
    if (req == USB_GET_DEV_PORT_PATH) {
        auto *p = static_cast<usb_device_port_path *>(arg);
        std::memset(p, 0, sizeof *p);
        p->udp_bus = 1;
        p->udp_port_level = 1;
        p->udp_port_no[0] = static_cast<uint8_t>(dev.pid & 0xffu);
        return 0;
    }
    if (req == USB_GET_PLUGTIME) {
        fake::plugtime_calls.fetch_add(1);
        if (dev.fail_plugtime) { errno = ENOTTY; return -1; }
        *static_cast<uint32_t *>(arg) = dev.plugtime;
        return 0;
    }
    if (req == USB_IFACE_DRIVER_ACTIVE) {
        int idx = *static_cast<int *>(arg);
        if (dev.on_iface_active_query) dev.on_iface_active_query(dev, idx);
        auto it = dev.iface_active.find(idx);
        if (it != dev.iface_active.end() && it->second) return 0;
        errno = ENXIO;
        return -1;
    }
    if (req == USB_IFACE_DRIVER_DETACH) {
        int idx = *static_cast<int *>(arg);
        dev.iface_active[idx] = false;
        return 0;
    }
    if (req == USB_DEVICEENUMERATE) {
        std::function<void()> hook = dev.on_device_enumerate;
        if (hook) {
            lock.unlock();
            hook();
            lock.lock();
        }
        return 0;
    }
    if (req == USB_SET_ALTINTERFACE) {
        fake::set_alt_calls.fetch_add(1);
        auto *a = static_cast<usb_alt_interface *>(arg);
        dev.set_alts.push_back({a->uai_interface_index, a->uai_alt_index});
        return 0;
    }
    if (req == USB_FS_INIT) {
        dev.fs_init_calls++;
        if (dev.freeze_clock_on_fs_init) fake::clock_ceiling_us = fake::now_us.load();
        auto *init = static_cast<usb_fs_init *>(arg);
        dev.endpoints = init->pEndpoints;
        dev.ep_max = init->ep_index_max;
        dev.started_eps.clear();
        return 0;
    }
    if (req == USB_FS_UNINIT) {
        fake::fs_uninit_calls.fetch_add(1);
        dev.endpoints = nullptr;
        dev.started_eps.clear();
        return 0;
    }
    if (req == USB_FS_OPEN) {
        auto *op = static_cast<usb_fs_open *>(arg);
        op->max_packet_length = static_cast<uint16_t>(op->max_bufsize / op->max_frames);
        return 0;
    }
    if (req == USB_FS_STOP) {
        fake::fs_stop_calls.fetch_add(1);
        std::function<void()> hook = dev.on_fs_stop;
        if (hook) {
            lock.unlock();
            hook();
            lock.lock();
        }
        return 0;
    }
    if (req == USB_FS_CLOSE) {
        fake::fs_close_calls.fetch_add(1);
        return 0;
    }
    if (req == USB_FS_START) {
        auto *st = static_cast<usb_fs_start *>(arg);
        if (dev.endpoints && dev.endpoints[st->ep_index].nFrames == 64) dev.timing_transfers++;
        dev.started_eps.push_back(st->ep_index);
        return 0;
    }
    if (req == USB_FS_COMPLETE) {
        if (dev.started_eps.empty()) { errno = EBUSY; return -1; }
        if (dev.complete_idx < dev.complete_delays_us.size())
            fake::now_us.fetch_add(dev.complete_delays_us[dev.complete_idx++]);
        unsigned ep = dev.started_eps.front();
        dev.started_eps.erase(dev.started_eps.begin());
        auto *c = static_cast<usb_fs_complete *>(arg);
        c->ep_index = static_cast<uint8_t>(ep);
        if (dev.endpoints && ep < dev.ep_max) {
            dev.endpoints[ep].status = 0;
            dev.endpoints[ep].aFrames = dev.endpoints[ep].nFrames;
        }
        return 0;
    }
    if (req == USB_DO_REQUEST) {
        fake::do_request_calls.fetch_add(1);
        auto *c = static_cast<usb_ctl_request *>(arg);
        uint8_t type = c->ucr_request.bmRequestType;
        uint8_t breq = c->ucr_request.bRequest;
        uint16_t wval = UGETW(c->ucr_request.wValue);
        uint16_t widx = UGETW(c->ucr_request.wIndex);
        uint16_t wlen = UGETW(c->ucr_request.wLength);
        uint8_t entity = static_cast<uint8_t>(widx >> 8);
        uint8_t cs = static_cast<uint8_t>(wval >> 8);
        uint8_t cn = static_cast<uint8_t>(wval & 0xffu);
        auto *data = static_cast<uint8_t *>(c->ucr_data);

        dev.controls.emplace_back(type, wval, widx);
        if (type == 0x80 && breq == 6 && !dev.product_string.empty()) {
            if (wlen > dev.product_string.size()) { errno = EPIPE; return -1; }
            std::memcpy(data, dev.product_string.data(), wlen);
            c->ucr_actlen = wlen;
            return 0;
        }
        // Endpoint rate SET_CUR (UAC1)
        if (type == 0x22 && breq == 1) {
            c->ucr_actlen = wlen;
            return 0;
        }
        // Feature unit controls
        if (dev.has_fu && entity == dev.fu_id) {
            if (type == 0xa1 && cs == 1 && (breq == 0x81 || breq == 1) && wlen == 1) {
                data[0] = dev.fu_mute;
                c->ucr_actlen = 1;
                return 0;
            }
            if (type == 0x21 && cs == 1 && breq == 1 && wlen == 1) {
                dev.fu_mute_attempts++;
                if (dev.fail_fu_mute_once) {
                    dev.fail_fu_mute_once = false;
                    errno = EPIPE;
                    return -1;
                }
                dev.fu_mute = data[0];
                c->ucr_actlen = 1;
                return 0;
            }
            if (type == 0xa1 && cs == 2 && cn < 3) {
                int16_t val = 0;
                if (breq == 0x81 || breq == 1) val = dev.fu_vol[cn];
                else if (breq == 0x82) val = dev.fu_min;
                else if (breq == 0x83) val = dev.fu_max;
                else if (breq == 0x84) val = dev.fu_res;
                else { errno = EPIPE; return -1; }
                data[0] = static_cast<uint8_t>(static_cast<uint16_t>(val) & 0xffu);
                data[1] = static_cast<uint8_t>(static_cast<uint16_t>(val) >> 8);
                c->ucr_actlen = 2;
                return 0;
            }
            if (type == 0x21 && cs == 2 && breq == 1 && cn < 3 && wlen == 2) {
                dev.fu_set_attempts[cn]++;
                if (dev.fail_fu_set_ch == static_cast<int>(cn)) {
                    if (dev.fail_fu_set_once) dev.fail_fu_set_ch = -1;
                    errno = EIO;
                    return -1;
                }
                dev.fu_vol[cn] = static_cast<int16_t>(data[0] | (static_cast<uint16_t>(data[1]) << 8));
                c->ucr_actlen = 2;
                return 0;
            }
        }
        // UAC2 clock selector
        if (dev.selector_pin.count(entity)) {
            if (type == 0xa1 && breq == 1 && cs == 1 && wlen == 1) {
                data[0] = dev.selector_pin[entity];
                c->ucr_actlen = 1;
                return 0;
            }
            if (type == 0x21 && breq == 1 && cs == 1 && wlen == 1) {
                dev.selector_pin[entity] = data[0];
                c->ucr_actlen = 1;
                return 0;
            }
        }
        // UAC2 clock source
        if (dev.clock_rate_hz.count(entity)) {
            uint32_t hz = dev.clock_rate_hz[entity];
            if (type == 0xa1 && breq == 2 && cs == 1) {
                if (wlen == 2) {
                    data[0] = 1; data[1] = 0;
                    c->ucr_actlen = 2;
                    return 0;
                }
                if (wlen >= 14) {
                    std::memset(data, 0, wlen);
                    data[0] = 1; data[1] = 0;
                    for (unsigned b = 0; b < 4; b++) {
                        data[2 + b] = static_cast<uint8_t>(hz >> (8 * b));
                        data[6 + b] = static_cast<uint8_t>(hz >> (8 * b));
                    }
                    c->ucr_actlen = wlen;
                    return 0;
                }
            }
            if (type == 0x21 && breq == 1 && cs == 1 && wlen == 4) {
                dev.clock_set_attempts++;
                dev.clock_current_hz[entity] = (uint32_t)data[0] | ((uint32_t)data[1] << 8) |
                    ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
                c->ucr_actlen = 4;
                return 0;
            }
            if (type == 0xa1 && breq == 1 && cs == 1 && wlen == 4) {
                if (dev.clock_current_hz.count(entity)) hz = dev.clock_current_hz[entity];
                if (dev.fail_clock_verify_once && hz == 48000) {
                    dev.fail_clock_verify_once = false;
                    errno = EPIPE;
                    return -1;
                }
                for (unsigned b = 0; b < 4; b++) data[b] = static_cast<uint8_t>(hz >> (8 * b));
                c->ucr_actlen = 4;
                return 0;
            }
        }
        errno = EPIPE;
        return -1;
    }
    errno = ENOTTY;
    return -1;
}

#define __PROSPERO__ 1
// Observe supervisor-owned retry state before its next virtual-time sleep.
template<class Pending, class Devices, class Streams>
static void usb_headset_test_supervisor(Pending& pending, const Devices& devices, const Streams& streams, std::mutex& mutex)
{
    std::lock_guard<std::mutex> lock(mutex);
    if (fake::watch_choice_reset.load()) {
        for (const auto& d : devices) if (!d.exhausted && !d.handback_failed) {
            assert(std::none_of(pending.begin(), pending.end(), [&](const auto& p) { return p.name == d.status.node; }));
            fake::choice_pending_cleared = true;
        }
    }
    unsigned outputs = 0, inputs = 0;
    for (const auto& d : devices) { outputs += !!d.status.active_out; inputs += !!d.status.active_in; }
    assert(outputs <= 1 && inputs <= 1);
    unsigned requested_out = 0, requested_in = 0;
    for (const auto& stream : streams) if (stream && !stream->stop) {
        requested_out += !!stream->requested_out; requested_in += !!stream->requested_in;
    }
    assert(requested_out <= 1 && requested_in <= 1);
    for (const auto& stream : streams) if (stream && stream->ready) {
        const std::string node = stream->device.node;
        if (fake::seed_active_pending.exchange(false)) {
            pending.push_back({node, 0u, 0u});
            fake::active_pending_seeded = true;
        } else if (fake::active_pending_seeded.load() &&
            std::none_of(pending.begin(), pending.end(), [&](const auto& p) { return p.name == node; })) {
            fake::active_pending_cleared = true;
        }
    }
}
#define USB_HEADSET_TEST 1
#define private public
#define ioctl fake_ioctl
#define open fake_open
#define close fake_close
#define opendir fake_opendir
#define readdir fake_readdir
#define closedir fake_closedir
#define usleep fake_usleep
#define clock_gettime fake_clock_gettime
#include "../src/usb_headset.cpp"
#undef clock_gettime
#undef usleep
#undef closedir
#undef readdir
#undef opendir
#undef close
#undef open
#undef ioctl
#undef private
#undef __PROSPERO__

static std::vector<uint8_t> fix_total_len(std::vector<uint8_t> d)
{
    d[2] = static_cast<uint8_t>(d.size() & 0xffu);
    d[3] = static_cast<uint8_t>(d.size() >> 8);
    return d;
}

// UAC1 duplex device: HS-only playback (24B) + HS-only capture alt 1 (24B) + FS/HS capture alt 2 (192B)
static std::vector<uint8_t> make_hs_play_fs_cap_desc()
{
    return fix_total_len({
        9, 2, 0, 0, 3, 1, 0, 0x80, 50,
        9, 4, 0, 0, 0, 1, 1, 0, 0,
        10, 0x24, 1, 0, 1, 0, 0, 2, 1, 2,
        // AS 1: playback HS-only (24B/pkt stereo S16)
        9, 4, 1, 0, 0, 1, 2, 0, 0,
        9, 4, 1, 1, 1, 1, 2, 0, 0,
        7, 0x24, 1, 1, 1, 1, 0,
        11, 0x24, 2, 1, 2, 2, 16, 1, 0x80, 0xbb, 0,
        9, 5, 0x01, 9, 24, 0, 1, 0, 0,
        // AS 2: capture alt 1 HS-only (24B mono), alt 2 FS/HS (192B stereo)
        9, 4, 2, 0, 0, 1, 2, 0, 0,
        9, 4, 2, 1, 1, 1, 2, 0, 0,
        7, 0x24, 1, 4, 1, 1, 0,
        11, 0x24, 2, 1, 1, 2, 16, 1, 0x80, 0xbb, 0,
        9, 5, 0x81, 5, 24, 0, 1, 0, 0,
        9, 4, 2, 2, 1, 1, 2, 0, 0,
        7, 0x24, 1, 4, 1, 1, 0,
        11, 0x24, 2, 1, 2, 2, 16, 1, 0x80, 0xbb, 0,
        9, 5, 0x81, 5, 192, 0, 1, 0, 0,
    });
}

// UAC1 capture-only USB 2.0 device with interval=4 (1000 us/pkt at HS, 96B mono S16)
static std::vector<uint8_t> make_iv4_cap_desc()
{
    return fix_total_len({
        9, 2, 0, 0, 2, 1, 0, 0x80, 50,
        9, 4, 0, 0, 0, 1, 1, 0, 0,
        9, 0x24, 1, 0, 1, 0, 0, 1, 1,
        9, 4, 1, 0, 0, 1, 2, 0, 0,
        9, 4, 1, 1, 1, 1, 2, 0, 0,
        7, 0x24, 1, 4, 1, 1, 0,
        11, 0x24, 2, 1, 1, 2, 16, 1, 0x80, 0xbb, 0,
        9, 5, 0x81, 5, 96, 0, 4, 0, 0,
    });
}

// UAC1 playback device with Feature Unit 2 (master mute + L/R volume)
static std::vector<uint8_t> make_fu_playback_desc()
{
    return fix_total_len({
        9, 2, 0, 0, 2, 1, 0, 0x80, 50,
        9, 4, 0, 0, 0, 1, 1, 0, 0,
        9, 0x24, 1, 0, 1, 0, 0, 1, 1,
        12, 0x24, 2, 1, 1, 1, 0, 2, 3, 0, 0, 0,
        10, 0x24, 6, 2, 1, 1, 1, 2, 2, 0, // ch0: mute; ch1/ch2: volume
        9, 0x24, 3, 3, 2, 3, 0, 2, 0,
        9, 4, 1, 0, 0, 1, 2, 0, 0,
        9, 4, 1, 1, 1, 1, 2, 0, 0,
        7, 0x24, 1, 1, 1, 1, 0,
        11, 0x24, 2, 1, 2, 2, 16, 1, 0x80, 0xbb, 0,
        9, 5, 0x01, 9, 192, 0, 1, 0, 0,
    });
}

// UAC2 playback device with Clock Selector 20 -> Pin 1 (CS 10), Pin 2 (CS 11)
static std::vector<uint8_t> make_uac2_clock_selector_desc()
{
    return fix_total_len({
        9, 2, 0, 0, 2, 1, 0, 0x80, 50,
        9, 4, 0, 0, 0, 1, 1, 0x20, 0,
        9, 0x24, 1, 0, 2, 1, 0, 0, 0,
        8, 0x24, 0x0a, 10, 3, 7, 0, 0,
        8, 0x24, 0x0a, 11, 3, 7, 0, 0,
        9, 0x24, 0x0b, 20, 2, 10, 11, 3, 0,
        17, 0x24, 2, 1, 1, 1, 0, 20, 2, 3, 0, 0, 0, 0, 0, 0, 0,
        9, 4, 1, 0, 0, 1, 2, 0x20, 0,
        9, 4, 1, 1, 1, 1, 2, 0x20, 0,
        16, 0x24, 1, 1, 0, 1, 1, 0, 0, 0, 2, 0, 0, 0, 0, 0,
        6, 0x24, 2, 1, 2, 16,
        7, 5, 0x01, 0x0d, 192, 0, 1,
    });
}

static void reset_driver_globals()
{
    g_stop = false;
    std::lock_guard<std::mutex> lock(g_mutex);
    g_started = false;
    g_done = false;
    g_status.clear();
    g_nodes.clear();
}

template <typename Pred>
static bool wait_for_fake(Pred pred, std::chrono::milliseconds timeout = std::chrono::seconds(5))
{
    std::unique_lock<std::mutex> lock(fake::mu);
    return fake::cv.wait_for(lock, timeout, pred);
}

template <typename Pred>
static bool wait_until_deadline(Pred pred, std::chrono::milliseconds timeout = std::chrono::seconds(5))
{
    auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!pred()) {
        auto now = std::chrono::steady_clock::now();
        if (now >= deadline) return false;
        std::unique_lock<std::mutex> lock(fake::mu);
        fake::cv.wait_until(lock, std::min(deadline, now + std::chrono::milliseconds(1)));
    }
    return true;
}

static void test_r2_3_choices_now()
{
    fake::reset();
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::prefs["usb_out_vid"] = 0x1111;
        fake::prefs["usb_out_pid"] = 0x0001;
        fake::prefs["usb_in_vid"] = 0x2222;
        fake::prefs["usb_in_pid"] = 0x0002;
        fake::prefs["speaker"] = 0;
        fake::prefs["microphone"] = 0;
    }
    auto c = choices_now();
    assert(!c.out_vid && !c.out_pid && !c.in_vid && !c.in_pid);
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::prefs["speaker"] = 4;
        fake::prefs["microphone"] = 1;
    }
    c = choices_now();
    assert(c.out_vid == 0x1111 && c.out_pid == 1 && !c.in_vid && !c.in_pid);
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::prefs["speaker"] = 3;
        fake::prefs["microphone"] = 4;
    }
    c = choices_now();
    assert(!c.out_vid && !c.out_pid && c.in_vid == 0x2222 && c.in_pid == 2);
}

static void test_r2_7_probe_node_unlocked()
{
    fake::reset();
    reset_driver_globals();
    fake::driver_mutex = &g_mutex;
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::FakeDev dev;
        dev.node = "/dev/ugen1.1";
        fake::devs[dev.node] = dev;
    }
    fake::check_mutex_unlocked_in_open = true;
    bool reserved = false;
    int fd = probe_node("/dev/ugen1.1", nullptr, reserved);
    assert(fd >= 0 && reserved);
    assert(fake::mutex_was_unlocked.load()); // g_mutex MUST NOT be held across open()
    fake_close(fd);
    unreserve_node("/dev/ugen1.1", nullptr);

    // Failed open must unreserve node and preserve errno.
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::devs["/dev/ugen1.1"].fail_open_permanently = true;
        fake::devs["/dev/ugen1.1"].open_errno = EBUSY;
    }
    fake::mutex_was_unlocked = false;
    fd = probe_node("/dev/ugen1.1", nullptr, reserved);
    assert(fd < 0 && errno == EBUSY && !reserved);
    assert(fake::mutex_was_unlocked.load());
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        assert(g_nodes.empty());
    }
    fake::check_mutex_unlocked_in_open = false;
}

static void test_r2_12_prefs_loaded_gate()
{
    fake::reset();
    reset_driver_globals();
    fake::pace_usleep = true;
    fake::prefs_ready = 0;
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::FakeDev dev;
        dev.node = "/dev/ugen1.1";
        dev.config_desc = make_fu_playback_desc();
        fake::devs[dev.node] = dev;
    }
    pthread_t th;
    assert(pthread_create(&th, nullptr, worker, nullptr) == 0);
    // Advance well past the 5 s startup delay while prefs_loaded() is still 0.
    assert(wait_until_deadline([] { return fake::now_us.load() >= 15000000u; }));
    assert(fake::opendir_calls.load() == 0);
    assert(fake::open_calls.load() == 0);
    // Once prefs load, discovery runs.
    fake::prefs_ready = 1;
    assert(wait_until_deadline([] { return fake::opendir_calls.load() > 0; }));
    assert(fake::opendir_calls.load() > 0);
    g_stop = true;
    pthread_join(th, nullptr);
    assert(g_done);

    // Also verify shutdown exits cleanly if stopped while prefs_loaded() stays 0.
    fake::reset();
    reset_driver_globals();
    fake::pace_usleep = true;
    fake::prefs_ready = 0;
    assert(pthread_create(&th, nullptr, worker, nullptr) == 0);
    assert(wait_until_deadline([] { return fake::now_us.load() >= 2000000u; }));
    g_stop = true;
    pthread_join(th, nullptr);
    assert(g_done && fake::opendir_calls.load() == 0);
}

static void test_r2_13_deadline_and_handback_timer()
{
    fake::reset();
    reset_driver_globals();
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::FakeDev dev;
        dev.node = "/dev/ugen1.1";
        dev.config_desc = make_fu_playback_desc();
        fake::devs[dev.node] = dev;
    }
    int fd = fake_open("/dev/ugen1.1", O_RDWR);
    assert(fd >= 0);
    fake::now_us = 10000000u; // 10000 ms
    uint8_t buf[2]{};
    errno = 0;
    assert(control(fd, 0xa1, 1, 0x0100, 0x0200, buf, 1, 9000) == -1);
    assert(errno == ETIMEDOUT);
    assert(fake::do_request_calls.load() == 0);
    fake_close(fd);

    // ga_release (3.5 s) must not eat the 6 s handback verification timer.
    fake::reset();
    reset_driver_globals();
    const uint64_t reattach_at_us = fake::now_us.load() + 7500000u; // 3.5 s ga_release + 4.0 s verify
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::ga_release_delay_us = 3500000u;
        fake::FakeDev dev;
        dev.node = "/dev/ugen1.1";
        dev.config_desc = make_fu_playback_desc();
        dev.iface_active[0] = false;
        dev.on_iface_active_query = [reattach_at_us](fake::FakeDev& d, int idx) {
            if (idx == 0 && fake::now_us.load() >= reattach_at_us) d.iface_active[0] = true;
        };
        fake::devs[dev.node] = dev;
    }
    Device d;
    bool busy = false;
    assert(inspect("/dev/ugen1.1", d, busy));
    Stream s;
    s.device = d.status;
    s.identity = d;
    s.formats = d.desc;
    s.fd = fake_open("/dev/ugen1.1", O_RDWR);
    s.game_id = 0;
    s.leased = true;
    s.detached[0] = true;
    s.rescue_slot = g_rescue.reserve();
    int idx0 = 0;
    assert(g_rescue.detach(s.rescue_slot, s.fd, &idx0) == 0);
    s.close_device();
    assert(!s.identity.handback_failed);
}

static void test_r2_16_r2_17_reselection_and_interval4()
{
    // R2-16 + R2-17: HS-only playback + FS-capable capture alt 2 at Full Speed keeps capture.
    fake::reset();
    reset_driver_globals();
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::prefs["usb_headset"] = USB_AUDIO_AUTOMATIC;
        fake::FakeDev dev;
        dev.node = "/dev/ugen1.1";
        dev.bcd_usb = 0x0200;
        dev.config_desc = make_hs_play_fs_cap_desc();
        // Transfer 0 (slot 0) = 64 ms, capture slot 4 = 0, transfer 1 (slot 1) = 64 ms, capture slot 5 = 0.
        dev.complete_delays_us = {64000, 0, 64000, 0};
        fake::devs[dev.node] = dev;
    }
    Device d;
    bool busy = false;
    assert(inspect("/dev/ugen1.1", d, busy));
    assert(d.status.can_play && d.status.can_record);
    Stream s;
    s.device = d.status;
    s.identity = d;
    assert(s.open_device(d));
    assert(s.speed == USB_AUDIO_FULL);
    assert(!s.formats.playback.present);
    assert(s.formats.capture.present && s.formats.capture.alt_setting == 2 && s.formats.capture.packet_capacity == 192);
    s.close_device();

    // R2-17: capture-only USB 2.0 interval-4 device resolves to HS at 1000 us/pkt.
    fake::reset();
    reset_driver_globals();
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::prefs["usb_headset"] = USB_AUDIO_AUTOMATIC;
        fake::FakeDev dev;
        dev.node = "/dev/ugen1.2";
        dev.bcd_usb = 0x0200;
        dev.config_desc = make_iv4_cap_desc();
        dev.complete_delays_us = {64000, 64000};
        fake::devs[dev.node] = dev;
    }
    Device d2;
    assert(inspect("/dev/ugen1.2", d2, busy));
    assert(!d2.status.can_play && d2.status.can_record);
    Stream s2;
    s2.device = d2.status;
    s2.identity = d2;
    assert(s2.open_device(d2));
    assert(s2.speed == USB_AUDIO_HIGH);
    assert(s2.formats.capture.present);
    s2.close_device();
}

static void test_r2_18_handback_all_detached_and_deadline()
{
    // Part A: two detached interfaces; iface 0 reattaches immediately, iface 1 never reattaches.
    fake::reset();
    reset_driver_globals();
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::FakeDev dev;
        dev.node = "/dev/ugen1.1";
        dev.config_desc = make_fu_playback_desc(); // interfaces 0 and 1
        dev.iface_active[0] = true;
        dev.iface_active[1] = false;
        fake::devs[dev.node] = dev;
    }
    Device d;
    bool busy = false;
    assert(inspect("/dev/ugen1.1", d, busy));
    Stream s;
    s.device = d.status;
    s.identity = d;
    s.formats = d.desc;
    s.fd = fake_open("/dev/ugen1.1", O_RDWR);
    s.leased = true;
    s.detached[0] = true;
    s.detached[1] = true;
    s.rescue_slot = g_rescue.reserve();
    int idx0 = 0;
    assert(g_rescue.detach(s.rescue_slot, s.fd, &idx0) == 0);
    // Restore iface 0 active while iface 1 stays inactive (ENXIO).
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::devs["/dev/ugen1.1"].iface_active[0] = true;
        fake::devs["/dev/ugen1.1"].iface_active[1] = false;
    }
    s.close_device();
    assert(s.identity.handback_failed); // Must fail because detached iface 1 never reattached!

    // Part B: slow node scan must stop at 6 s deadline mid-scan.
    fake::reset();
    reset_driver_globals();
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        for (int n = 1; n <= 15; n++) {
            fake::FakeDev dev;
            dev.node = "/dev/ugen1." + std::to_string(n);
            dev.vid = 0x1234;
            dev.pid = static_cast<uint16_t>(n);
            dev.desc_delay_us = 1000000u; // 1 s per node probe
            dev.config_desc = make_fu_playback_desc();
            fake::devs[dev.node] = dev;
        }
    }
    Device d2;
    assert(inspect("/dev/ugen1.1", d2, busy));
    Stream s2;
    s2.device = d2.status;
    s2.identity = d2;
    s2.formats = d2.desc;
    s2.fd = fake_open("/dev/ugen1.1", O_RDWR);
    s2.leased = true;
    s2.detached[0] = true;
    s2.rescue_slot = g_rescue.reserve();
    assert(g_rescue.detach(s2.rescue_slot, s2.fd, &idx0) == 0);
    uint64_t before = fake::now_us.load();
    unsigned opens_before = fake::open_calls.load();
    s2.close_device();
    uint64_t elapsed_ms = (fake::now_us.load() - before) / 1000u;
    assert(s2.identity.handback_failed);
    assert(fake::open_calls.load() - opens_before <= 7u); // Stopped mid-scan, not all 15 nodes
    assert(elapsed_ms <= 7500u);
}

static void test_r2_19_state_restoration()
{
    // Part A: a transient write failure must leave digital playback audible;
    // only close restores the originally muted, attenuated hardware state.
    fake::reset();
    reset_driver_globals();
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::prefs["headset_volume"] = 0;
        fake::FakeDev dev;
        dev.node = "/dev/ugen1.1";
        dev.config_desc = make_fu_playback_desc();
        dev.has_fu = true;
        dev.fu_id = 2;
        dev.fu_mute = 1;
        dev.fu_vol[1] = -10 * 256;
        dev.fu_vol[2] = -12 * 256;
        fake::devs[dev.node] = dev;
    }
    Device d;
    bool busy = false;
    assert(inspect("/dev/ugen1.1", d, busy));
    Stream s;
    s.device = d.status;
    s.identity = d;
    s.formats = d.desc;
    s.fd = fake_open("/dev/ugen1.1", O_RDWR);
    s.open_volume();
    assert(s.hardware_volume);
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        assert(fake::devs["/dev/ugen1.1"].fu_mute == 1);
        fake::prefs["headset_volume"] = 5;
        fake::devs["/dev/ugen1.1"].fail_fu_mute_once = true; // Failed unmute leaves DAC muted.
    }
    s.apply_volume();
    assert(!s.hardware_volume);
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        const auto& dev = fake::devs["/dev/ugen1.1"];
        assert(dev.fu_mute == 0 && dev.fu_vol[1] == 0 && dev.fu_vol[2] == 0);
        fake::ga_queued = 3000;
        fake::ga_sample = 0.25f;
    }
    // Drive real digital gain and packet encoding with nonzero game audio.
    s.feed_out = true;
    s.game_id = 0;
    Slot& slot = s.slots[0];
    slot.format = &s.formats.playback;
    assert(usb_audio_geometry(slot.format, USB_AUDIO_FULL, &slot.geometry));
    slot.packets = slot.geometry.packets;
    slot.packet_bytes = slot.geometry.bytes;
    s.fill_output(slot);
    assert(fabs(s.counts.output_peak - 0.25 * headset_volume_gain(5)) < 1e-6);
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        const auto& dev = fake::devs["/dev/ugen1.1"];
        for (unsigned ch = 1; ch <= 2; ch++) {
            int16_t sample = (int16_t)uac_le16(slot.buffer[0] + (slot.geometry.samples - 1) * 4 + (ch - 1) * 2);
            double audible = dev.fu_mute ? 0 : sample * pow(10.0, dev.fu_vol[ch] / (256.0 * 20));
            assert(audible > 0);
        }
    }
    // Mid-stream failure: queued unity buffers must drain before hardware rises.
    for (unsigned i = 0; i < USB_AUDIO_TRANSFERS; i++) {
        Slot& out = s.slots[i];
        out.format = &s.formats.playback;
        assert(usb_audio_geometry(out.format, USB_AUDIO_FULL, &out.geometry));
        out.packets = out.geometry.packets;
        out.packet_bytes = out.geometry.bytes;
        s.prepare(i, true);
        for (unsigned p = 0; p < out.packets; p++)
            for (unsigned n = 0; n < out.packet_bytes; n += 2) put_le(out.buffer[p] + n, 8192, 2);
        assert(s.start(i));
    }
    s.hardware_volume = true;
    s.hardware_known = true;
    s.hardware_settled = false;
    s.output_active = true;
    s.hardware_muted = false;
    s.volume = {1.0f, 1};
    unsigned streaming_mute_attempts;
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        auto& dev = fake::devs["/dev/ugen1.1"];
        dev.fu_mute = 0;
        streaming_mute_attempts = dev.fu_mute_attempts;
        dev.fu_vol[1] = dev.fu_vol[2] = -12 * 256;
        s.hardware_current[1] = s.hardware_current[2] = -12 * 256;
        dev.fail_fu_set_ch = 2;
        dev.fail_fu_set_once = true;
    }
    s.apply_volume();
    assert(!s.hardware_volume);
    for (unsigned n = 0; n < USB_AUDIO_TRANSFERS; n++) {
        {
            std::lock_guard<std::mutex> lock(fake::mu);
            const auto& dev = fake::devs["/dev/ugen1.1"];
            assert(dev.fu_mute_attempts == streaming_mute_attempts && dev.fu_vol[1] < 0 && dev.fu_vol[2] < 0);
            fake::ga_queued = 3000;
        }
        usb_fs_complete complete{};
        assert(fake_ioctl(s.fd, USB_FS_COMPLETE, &complete) == 0 && complete.ep_index == n);
        s.slots[n].busy = false;
        // Every other original unity-gain buffer remains untouched until its completion.
        for (unsigned pending = n + 1; pending < USB_AUDIO_TRANSFERS; pending++) {
            assert(s.slots[pending].busy);
            assert((int16_t)uac_le16(s.slots[pending].buffer[0]) == 8192);
        }
        assert(s.submit(n, false));
        const int16_t first = (int16_t)uac_le16(s.slots[n].buffer[0]);
        assert(first > 0 && first <= (int16_t)(0.25f * headset_volume_gain(5) * 32768) + 1);
    }
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        const auto& dev = fake::devs["/dev/ugen1.1"];
        assert(dev.fu_mute == 0 && dev.fu_vol[1] == 0 && dev.fu_vol[2] == 0);
        assert(dev.fu_mute_attempts == streaming_mute_attempts + 1);
    }
    s.close_device();
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        const auto& dev = fake::devs["/dev/ugen1.1"];
        assert(dev.fu_mute == 1 && dev.fu_vol[1] == -10 * 256 && dev.fu_vol[2] == -12 * 256);
    }

    // Part B: normal close restores saved original FU volume & mute; dead kernel-free still resets alt.
    fake::reset();
    reset_driver_globals();
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::prefs["headset_volume"] = 8;
        fake::FakeDev dev;
        dev.node = "/dev/ugen1.1";
        dev.config_desc = make_fu_playback_desc();
        dev.has_fu = true;
        dev.fu_id = 2;
        dev.fu_mute = 1;
        dev.fu_vol[1] = -14 * 256;
        dev.fu_vol[2] = -16 * 256;
        fake::devs[dev.node] = dev;
    }
    assert(inspect("/dev/ugen1.1", d, busy));
    Stream s2;
    s2.device = d.status;
    s2.identity = d;
    s2.formats = d.desc;
    s2.fd = fake_open("/dev/ugen1.1", O_RDWR);
    s2.touched[1] = true;
    s2.open_volume();
    assert(s2.hardware_volume);
    // An expired deadline must retain every dirty control for later restore.
    unsigned controls_before = fake::do_request_calls.load();
    s2.restore_volume(now_ms());
    assert(fake::do_request_calls.load() == controls_before);
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::devs["/dev/ugen1.1"].fail_fu_set_ch = 2;
    }
    s2.restore_volume(now_ms() + 1000);
    unsigned left_attempts, mute_attempts, right_attempts;
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        auto& dev = fake::devs["/dev/ugen1.1"];
        left_attempts = dev.fu_set_attempts[1];
        right_attempts = dev.fu_set_attempts[2];
        mute_attempts = dev.fu_mute_attempts;
        assert(dev.fu_vol[2] != -16 * 256);
        dev.fail_fu_set_ch = -1;
    }
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::devs["/dev/ugen1.1"].fail_fu_set_ch = 2;
        fake::devs["/dev/ugen1.1"].fail_fu_set_once = true;
    }
    s2.dead = true; // EIO on kernel-free device, NOT gone!
    s2.leased = false;
    s2.gone = false;
    s2.close_device();
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        const auto& dev = fake::devs["/dev/ugen1.1"];
        assert(dev.fu_mute == 1 && dev.fu_vol[1] == -14 * 256 && dev.fu_vol[2] == -16 * 256);
        assert(dev.fu_set_attempts[1] == left_attempts && dev.fu_mute_attempts == mute_attempts);
        assert(dev.fu_set_attempts[2] == right_attempts + 2);
        bool reset_alt = false;
        for (auto p : dev.set_alts) if (p.first == 1 && p.second == 0) reset_alt = true;
        assert(reset_alt); // Dead kernel-free device still reset to zero_alt!
    }
}

static void test_r2_22_clock_selector_fallback_and_restore()
{
    fake::reset();
    reset_driver_globals();
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::FakeDev dev;
        dev.node = "/dev/ugen1.1";
        dev.config_desc = make_uac2_clock_selector_desc();
        dev.selector_pin[20] = 1;
        dev.clock_rate_hz[10] = 44100; // Pin 1 lacks 48 kHz
        dev.clock_rate_hz[11] = 48000; // Pin 2 supports 48 kHz
        fake::devs[dev.node] = dev;
    }
    Device d;
    bool busy = false;
    assert(inspect("/dev/ugen1.1", d, busy));
    Stream s;
    s.device = d.status;
    s.identity = d;
    s.formats = d.desc;
    s.fd = fake_open("/dev/ugen1.1", O_RDWR);
    assert(s.clock_rate(s.formats.playback));
    assert(s.formats.playback.clock_source == 11 && s.formats.playback.selector_pin[0] == 2);
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        assert(fake::devs["/dev/ugen1.1"].selector_pin[20] == 2);
    }
    // Closing must restore clock selector back to original pin 1.
    s.close_device();
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        assert(fake::devs["/dev/ugen1.1"].selector_pin[20] == 1);
    }

    // When all pins fail, selector must be restored back to original pin 1.
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::devs["/dev/ugen1.1"].clock_rate_hz[11] = 96000;
        fake::devs["/dev/ugen1.1"].selector_pin[20] = 1;
    }
    Stream s2;
    s2.device = d.status;
    s2.identity = d;
    s2.formats = d.desc;
    s2.fd = fake_open("/dev/ugen1.1", O_RDWR);
    assert(!s2.clock_rate(s2.formats.playback));
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        assert(fake::devs["/dev/ugen1.1"].selector_pin[20] == 1);
    }
    s2.close_device();
}

static void test_w4_b7_controls()
{
    fake::reset();
    reset_driver_globals();
    const std::string node = "/dev/ugen1.1";
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::FakeDev dev;
        dev.node = node;
        dev.config_desc = make_fu_playback_desc();
        dev.has_fu = true;
        dev.fu_mute = 1;
        dev.fu_vol[1] = dev.fu_vol[2] = -12 * 256;
        dev.fail_fu_set_ch = 2; // Permanent single-channel failure.
        fake::devs[node] = dev;
    }
    Device d;
    bool busy = false;
    assert(inspect(node, d, busy));
    Stream s;
    s.device = d.status; s.identity = d; s.formats = d.desc;
    s.fd = fake_open(node.c_str(), O_RDWR);
    s.open_volume();
    assert(!s.hardware_volume);
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        const auto& dev = fake::devs[node];
        assert(dev.fu_vol[1] == -12 * 256 && dev.fu_vol[2] == -12 * 256);
        assert(dev.fu_mute == 0);
    }
    // Odd/truncated strings must preserve the caller's fallback name.
    for (const auto& bytes : std::vector<std::vector<uint8_t>>{{3, 3, 'X'}, {5, 3, 'X', 0, 'Y'}, {4, 2, 'X', 0}}) {
        {
            std::lock_guard<std::mutex> lock(fake::mu);
            fake::devs[node].product_string = bytes;
        }
        char name[32] = "fallback";
        product_name(s.fd, 1, name, sizeof name);
        assert(!strcmp(name, "fallback"));
    }
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::devs[node].product_string = {4, 3, 'X', 0};
    }
    char name[32] = "fallback";
    product_name(s.fd, 1, name, sizeof name);
    assert(!strcmp(name, "X"));
    s.close_device();

    for (unsigned access : {0u, 1u, 2u, 3u}) {
        fake::reset();
        reset_driver_globals();
        {
            std::lock_guard<std::mutex> lock(fake::mu);
            fake::FakeDev dev;
            dev.node = node;
            dev.clock_rate_hz[10] = 48000;
            dev.clock_current_hz[10] = 44100;
            fake::devs[node] = dev;
        }
        Stream clock;
        clock.fd = fake_open(node.c_str(), O_RDWR);
        uac_format f{};
        f.clock_source = 10;
        f.clock_controls = (uint8_t)access;
        // Only a declared read-only clock (1) skips SET_CUR; others are tried and verified.
        assert(clock.try_clock_path(f, now_ms() + 2000) == (access != 1));
        {
            std::lock_guard<std::mutex> lock(fake::mu);
            assert(fake::devs[node].clock_set_attempts == (access != 1 ? 1u : 0u));
            if (access == 1) assert(fake::devs[node].clock_current_hz[10] == 44100);
        }
        clock.close_device();
        {
            std::lock_guard<std::mutex> lock(fake::mu);
            assert(fake::devs[node].clock_current_hz[10] == 44100);
        }
    }
    // A candidate that changes its clock then fails verification must roll back.
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::devs[node].fail_clock_verify_once = true;
    }
    Stream rollback;
    rollback.fd = fake_open(node.c_str(), O_RDWR);
    uac_format f{};
    f.clock_source = 10; f.clock_controls = 3;
    assert(!rollback.try_clock_path(f, now_ms() + 2000));
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        assert(fake::devs[node].clock_current_hz[10] == 44100);
    }
    rollback.close_device();
}

static void test_r2_23_measure_speed_stall()
{
    fake::reset();
    reset_driver_globals();
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::FakeDev dev;
        dev.node = "/dev/ugen1.1";
        dev.config_desc = make_fu_playback_desc();
        // Transfer 0 delayed 43 ms (looks like FS), transfer 1 arrives 50 us later (already done).
        dev.complete_delays_us = {43000, 50};
        fake::devs[dev.node] = dev;
    }
    Device d;
    bool busy = false;
    assert(inspect("/dev/ugen1.1", d, busy));
    Stream s;
    s.device = d.status;
    s.identity = d;
    s.formats = d.desc;
    s.fd = fake_open("/dev/ugen1.1", O_RDWR);
    usb_fs_init init{}; init.pEndpoints = s.endpoints; init.ep_index_max = kSlots;
    assert(s.io(USB_FS_INIT, &init, "init"));
    for (unsigned i = 0; i < USB_AUDIO_TRANSFERS; i++) s.slots[i].format = &s.formats.playback;
    assert(!s.measure_speed());
    assert(s.speed == USB_AUDIO_UNKNOWN); // Must NOT misclassify HS as FS!

    // Clean HS measurement on both pipelined transfers succeeds.
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::devs["/dev/ugen1.1"].complete_delays_us = {8000, 8000};
        fake::devs["/dev/ugen1.1"].complete_idx = 0;
    }
    assert(s.measure_speed());
    assert(s.speed == USB_AUDIO_HIGH);
    s.close_device();
}

static void test_r2_24_stale_game_audio_reselection()
{
    fake::reset();
    reset_driver_globals();
    Device d;
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::FakeDev dev;
        dev.node = "/dev/ugen1.1";
        dev.config_desc = make_fu_playback_desc();
        fake::devs[dev.node] = dev;
    }
    bool busy = false;
    assert(inspect("/dev/ugen1.1", d, busy));
    Stream s;
    s.device = d.status;
    s.identity = d;
    s.formats = d.desc;
    s.feed_out = true;
    s.game_id = 0;
    Slot& slot = s.slots[0];
    slot.format = &s.formats.playback;
    assert(usb_audio_geometry(slot.format, USB_AUDIO_FULL, &slot.geometry));
    slot.packets = slot.geometry.packets;
    slot.packet_bytes = slot.geometry.bytes;

    // Select -> Deselect -> Reselect with stale backlog queued.
    fake::ext_sel_out = 1;
    s.fill_output(slot);
    fake::ext_sel_out = 0;
    s.fill_output(slot);
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::ga_calls.clear();
        fake::ga_queued = 4800; // 100 ms total, 3600 stale + 1200 fresh (< 2400 prime threshold)
        fake::ga_stale_frames = 3600;
        fake::ga_gap = 0;
    }
    fake::ext_sel_out = 1;
    s.fill_output(slot);
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        assert(!fake::ga_calls.empty());
        // First call on reselection MUST discard stale records (max_bytes==0, stale_ms==USB_AUDIO_STALE_MS).
        assert(fake::ga_calls[0].max_bytes == 0 && fake::ga_calls[0].stale_ms == USB_AUDIO_STALE_MS);
        // Only 1200 fresh frames remain (< 2400 prime), so stale backlog did NOT trigger playback.
        assert(!s.game_state.playing);
        // Steady-state reads keep every queued record (no age cut beyond reselection).
        fake::ga_calls.clear();
        fake::ga_queued = 3000;
    }
    s.fill_output(slot);
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        assert(s.game_state.playing);
        bool saw_read = false;
        for (const auto& call : fake::ga_calls) {
            if (call.max_bytes > 0) {
                assert(call.stale_ms == 0);
                saw_read = true;
            }
        }
        assert(saw_read);
    }
}

static void test_exhausted_connection_check()
{
    fake::reset();reset_driver_globals();
    const std::string node = "/dev/ugen1.3";
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::FakeDev dev;dev.node = node;dev.config_desc = make_fu_playback_desc();
        fake::devs[node] = dev;
    }
    Device known, fresh;bool busy = false;
    assert(inspect(node, known, busy));
    const unsigned descriptors = fake::descriptor_calls.load();
    const unsigned controls = fake::do_request_calls.load();
    const unsigned plugtimes = fake::plugtime_calls.load();
    for(bool failed:{false,true}) {
        known.exhausted = true;known.handback_failed = failed;
        assert(inspect(node, fresh, busy, &known) && !busy);
        assert(fresh.exhausted && fresh.handback_failed == failed);
        assert(fake::descriptor_calls.load() == descriptors && fake::do_request_calls.load() == controls);
        std::lock_guard<std::mutex> lock(fake::mu);assert(fake::fds.empty());
    }
    assert(fake::plugtime_calls.load() == plugtimes + 2);
    {
        std::lock_guard<std::mutex> lock(fake::mu);++fake::devs[node].plugtime;
    }
    assert(inspect(node, fresh, busy, &known) && fresh.plugtime != known.plugtime);
    assert(fake::descriptor_calls.load() == descriptors + 1);
    // Unsupported plugtime queries and unknown identities require full inspection.
    {
        std::lock_guard<std::mutex> lock(fake::mu);fake::devs[node].fail_plugtime = true;
    }
    assert(inspect(node, fresh, busy, &known) && fresh.plugtime == 0);
    known.plugtime = 0;
    {
        std::lock_guard<std::mutex> lock(fake::mu);fake::devs[node].fail_plugtime = false;
    }
    assert(inspect(node, fresh, busy, &known) && fresh.plugtime != 0);
    assert(fake::descriptor_calls.load() == descriptors + 3);
}

static void test_r2_25_r2_8_worker_discovery()
{
    // R2-25: 6 busy probes must back off (not permanently suppress) and succeed on 7th.
    fake::reset();
    reset_driver_globals();
    fake::pace_usleep = true;
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::prefs["usb_headset"] = USB_AUDIO_OFF; // discover without spawning streams
        fake::FakeDev dev;
        dev.node = "/dev/ugen1.2";
        dev.config_desc = make_fu_playback_desc();
        dev.busy_count = 6;
        fake::devs[dev.node] = dev;
    }
    pthread_t th;
    assert(pthread_create(&th, nullptr, worker, nullptr) == 0);
    assert(wait_until_deadline([] { return usb_headset_devices(nullptr, 0) != 0; }));
    assert(usb_headset_devices(nullptr, 0) == 1);
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        assert(fake::devs["/dev/ugen1.2"].open_attempts == 7u);
    }
    g_stop = true;
    pthread_join(th, nullptr);

    // R2-8: exhausted device must not cause repeated inspect/open every second when nodes are unchanged.
    fake::reset();
    reset_driver_globals();
    fake::pace_usleep = true;
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::prefs["usb_headset"] = USB_AUDIO_AUTOMATIC;
        fake::FakeDev dev;
        dev.node = "/dev/ugen1.3";
        dev.bcd_usb = 0x0200;
        dev.config_desc = make_fu_playback_desc();
        // Make measure_speed fail every time (>1400 us/pkt regardless of extra worker
        // clock ticks) so the device exhausts its 3 retries deterministically.
        dev.complete_delays_us = {200000, 200000, 200000, 200000, 200000, 200000, 200000, 200000};
        fake::devs[dev.node] = dev;
    }
    assert(pthread_create(&th, nullptr, worker, nullptr) == 0);
    // Fake time decides progress; real time only bounds a stalled worker.
    assert(wait_until_deadline([] {
        usb_headset_device snap[4]{};
        return usb_headset_devices(snap, 4) >= 1 && std::strstr(snap[0].reason, "exhausted");
    }));
    uint64_t settle = fake::now_us.load() + 2000000u;
    fake::clock_ceiling_us = settle;
    assert(wait_until_deadline([&] { return fake::now_us.load() >= settle; }));
    unsigned opens_after = fake::open_calls.load();
    uint64_t quiet_until = settle + 6000000u;
    fake::clock_ceiling_us = quiet_until;
    assert(wait_until_deadline([&] { return fake::now_us.load() >= quiet_until; }));
    assert(fake::open_calls.load() == opens_after);
    // An unchanged exhausted node gets one plugtime query, no descriptors or controls.
    const unsigned descriptors = fake::descriptor_calls.load();
    const unsigned controls = fake::do_request_calls.load();
    const unsigned plugtimes = fake::plugtime_calls.load();
    quiet_until += 31000000u;
    fake::clock_ceiling_us = quiet_until;
    assert(wait_until_deadline([&] { return fake::now_us.load() >= quiet_until; }));
    assert(fake::open_calls.load() == opens_after + 1);
    assert(fake::plugtime_calls.load() == plugtimes + 1);
    assert(fake::descriptor_calls.load() == descriptors && fake::do_request_calls.load() == controls);
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        assert(fake::fds.empty());
    }
    // Same node, same descriptors, new plugtime: the slow pending probe must recover.
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        auto& dev = fake::devs["/dev/ugen1.3"];
        ++dev.plugtime;
        dev.complete_idx = 0;
        dev.complete_delays_us = {64000, 64000};
        dev.freeze_clock_on_fs_init = true;
    }
    fake::clock_ceiling_us = quiet_until + 31000000u;
    assert(wait_until_deadline([] {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (const auto& entry : g_nodes) {
            auto* stream = static_cast<const Stream*>(entry.second);
            // A probe reserves the node with a null owner; only streams count.
            if (entry.first == "/dev/ugen1.3" && stream && stream->ready && stream->actual_play) return true;
        }
        return false;
    }));
    assert(fake::open_calls.load() > opens_after);
    // A stale discovery retry for a live stream must be removed at the next scan.
    fake::seed_active_pending = true;
    assert(wait_until_deadline([] { return fake::active_pending_seeded.load(); }));
    fake::clock_ceiling_us = fake::now_us.load() + 2000000u;
    assert(wait_until_deadline([] { return fake::active_pending_cleared.load(); }));
    g_stop = true;
    pthread_join(th, nullptr);
    // R2-8: exhausted device must not cause repeated inspect/open every second when nodes are unchanged.
    fake::reset();
    reset_driver_globals();
    fake::pace_usleep = true;
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::prefs["usb_headset"] = USB_AUDIO_AUTOMATIC;
        fake::FakeDev dev;
        dev.node = "/dev/ugen1.3";
        dev.bcd_usb = 0x0200;
        dev.config_desc = make_fu_playback_desc();
        // Make measure_speed fail every time (>1400 us/pkt regardless of extra worker
        // clock ticks) so the device exhausts its 3 retries deterministically.
        dev.complete_delays_us = {200000, 200000, 200000, 200000, 200000, 200000, 200000, 200000};
        fake::devs[dev.node] = dev;
    }
    assert(pthread_create(&th, nullptr, worker, nullptr) == 0);
    // Fake time decides progress; real time only bounds a stalled worker.
    assert(wait_until_deadline([] {
        usb_headset_device snap[4]{};
        return usb_headset_devices(snap, 4) >= 1 && std::strstr(snap[0].reason, "exhausted");
    }));
    // A settings choice clears the exhausted node's scheduled 30 s discovery retry.
    fake::watch_choice_reset = true;
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::prefs["usb_headset"] = USB_AUDIO_OFF;
    }
    fake::clock_ceiling_us = fake::now_us.load() + 2000000u;
    assert(wait_until_deadline([] { return fake::choice_pending_cleared.load(); }));
    g_stop = true;
    pthread_join(th, nullptr);
}

static void test_all_fu_diagnostics()
{
    fake::reset();
    reset_driver_globals();
    const std::string node = "/dev/ugen1.1";
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::FakeDev dev;
        dev.node = node;
        dev.has_fu = true;
        dev.config_desc = make_fu_playback_desc();
        for (size_t off = 9; off < dev.config_desc.size(); off += dev.config_desc[off]) {
            if (dev.config_desc[off + 1] != 0x24 || dev.config_desc[off + 2] != 3) continue;
            const std::vector<uint8_t> mic = {
                12, 0x24, 2, 7, 1, 2, 0, 1, 0, 0, 0, 0,
                9, 0x24, 6, 8, 7, 1, 3, 3, 0,
                13, 0x24, 4, 6, 2, 2, 8, 2, 3, 0, 0, 0, 0,
            };
            dev.config_desc[off + 7] = 6;
            dev.config_desc.insert(dev.config_desc.begin() + off, mic.begin(), mic.end());
            break;
        }
        dev.config_desc = fix_total_len(dev.config_desc);
        fake::devs[node] = dev;
    }
    Device d;
    bool busy = false;
    assert(inspect(node, d, busy));
    Stream s;
    s.device = d.status; s.identity = d; s.formats = d.desc;
    s.fd = fake_open(node.c_str(), O_RDWR);
    s.open_volume();
    assert(s.feature.id == 2 && s.hardware_volume);
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        unsigned mic_reads = 0;
        for (const auto& c : fake::devs[node].controls) {
            if (std::get<0>(c) == 0x21) assert(std::get<2>(c) == 0x0200);
            if (std::get<2>(c) == 0x0800) {
                assert(std::get<0>(c) == 0xa1);
                mic_reads++;
            }
        }
        assert(mic_reads == 4); // Master/channel mute + volume advertised by microphone FU.
        fake::devs[node].controls.clear();
    }
    s.diagnose_controls();
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        assert(fake::devs[node].controls.empty()); // Diagnostics run only once for this open.
    }
    s.close_device();
}

static void test_known_idle_busy_retry()
{
    fake::reset();
    reset_driver_globals();
    const std::string node = "/dev/ugen1.1";
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::prefs["usb_headset"] = USB_AUDIO_OFF;
        fake::FakeDev dev;
        dev.node = node;
        dev.config_desc = make_fu_playback_desc();
        fake::devs[node] = dev;
    }
    pthread_t th;
    assert(pthread_create(&th, nullptr, worker, nullptr) == 0);
    assert(wait_until_deadline([] { return usb_headset_devices(nullptr, 0) == 1; }));
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::devs[node].busy_count = 2;
        fake::FakeDev other;
        other.node = "/dev/ugen1.2";
        other.pid++;
        other.config_desc = make_fu_playback_desc();
        fake::devs[other.node] = other; // Node change forces refresh of the known idle headset.
    }
    usb_headset_device snap[2]{};
    assert(wait_until_deadline([&] {
        {
            std::lock_guard<std::mutex> lock(fake::mu);
            if (fake::devs[node].open_attempts < 4) return false;
        }
        // Open counts precede publication; the new node also has a discovery settle delay.
        return usb_headset_devices(snap, 2) == 2;
    }));
    assert(snap[0].vid == 0x0b0e && snap[0].pid == 0x0e37 && snap[0].name[0]);
    g_stop = true;
    pthread_join(th, nullptr);
}

static void test_measured_capture_only_selection()
{
    fake::reset();
    reset_driver_globals();
    fake::pace_usleep = true;
    fake::clock_ceiling_us = 8200000u;
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::prefs["usb_headset"] = USB_AUDIO_AUTOMATIC;
        fake::prefs["speaker"] = 0; // automatic output
        fake::prefs["microphone"] = 4; // explicit USB microphone
        fake::prefs["usb_in_vid"] = 0x0b0e;
        fake::prefs["usb_in_pid"] = 0x0e37;
        fake::FakeDev mic;
        mic.node = "/dev/ugen1.1";
        mic.config_desc = make_hs_play_fs_cap_desc();
        // Keep supervisor clock ticks out of the two timing measurements.
        mic.freeze_clock_on_fs_init = true;
        mic.complete_delays_us = {64000, 0, 64000, 0};
        fake::devs[mic.node] = mic;
        fake::FakeDev out;
        out.node = "/dev/ugen1.2";
        out.pid = 0x0e38;
        out.bcd_usb = 0x0110; // Known FS: no timing measurement race.
        out.config_desc = make_fu_playback_desc();
        out.complete_delays_us = {64000, 64000};
        fake::devs[out.node] = out;
    }
    pthread_t th;
    assert(pthread_create(&th, nullptr, worker, nullptr) == 0);
    // Wait for the pump's measured capability, not merely active=1 at launch.
    assert(wait_until_deadline([] {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (const auto& entry : g_nodes) {
            const auto *stream = static_cast<const Stream *>(entry.second);
            if (stream && !strcmp(stream->device.node, "/dev/ugen1.1"))
                return stream->ready && !stream->actual_play && stream->actual_record;
        }
        return false;
    }));
    // Allow the next policy tick without a 500 ms pump-stall clock jump.
    fake::clock_ceiling_us = 8600000u;
    assert(wait_until_deadline([] {
        usb_headset_device snap[2]{};
        if (usb_headset_devices(snap, 2) != 2) return false;
        return !snap[0].can_play && snap[0].can_record && snap[0].active_in && !snap[0].active_out &&
            snap[1].active_out;
    }));
    assert(wait_until_deadline([] {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (const auto& entry : g_nodes) {
            const auto *stream = static_cast<const Stream *>(entry.second);
            if (stream && !strcmp(stream->device.node, "/dev/ugen1.2"))
                return stream->ready && stream->actual_play && stream->requested_out;
        }
        return false;
    }));
    // Stop retaining this measured capture-only device for capture. Reaping
    // forces rediscovery; its descriptor must not resurrect HS-only playback.
    unsigned mic_inits, out_inits;
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::prefs["usb_in_pid"] = 0xffff; // Explicit input with no matching device.
        mic_inits = fake::devs["/dev/ugen1.1"].fs_init_calls;
        out_inits = fake::devs["/dev/ugen1.2"].fs_init_calls;
        assert(fake::devs["/dev/ugen1.2"].timing_transfers == 0);
    }
    // Advance virtual time in small steps; no wall-clock delay decides success.
    for (uint64_t t = 8700000; t <= 12500000; t += 100000) {
        fake::clock_ceiling_us = t;
        assert(wait_until_deadline([&] {
            std::lock_guard<std::mutex> lock(fake::mu);
            return fake::now_us.load() >= t || fake::devs["/dev/ugen1.1"].fs_init_calls > mic_inits;
        }));
        std::lock_guard<std::mutex> lock(fake::mu);
        assert(fake::devs["/dev/ugen1.1"].fs_init_calls == mic_inits);
        assert(fake::devs["/dev/ugen1.2"].fs_init_calls == out_inits);
    }
    assert(wait_until_deadline([] {
        usb_headset_device snap[2]{};
        if (usb_headset_devices(snap, 2) != 2) return false;
        std::lock_guard<std::mutex> lock(g_mutex);
        return !snap[0].can_play && snap[0].can_record && !snap[0].active && snap[1].active_out &&
            g_nodes.size() == 1 && g_nodes[0].first == "/dev/ugen1.2";
    }));
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        assert(fake::devs["/dev/ugen1.1"].fs_init_calls == mic_inits);
        assert(fake::devs["/dev/ugen1.2"].fs_init_calls == out_inits);
        // Same-node replug with identical descriptors must clear measurement.
        fake::devs["/dev/ugen1.1"].plugtime++;
        fake::devs["/dev/ugen1.1"].complete_idx = 0;
        fake::devs["/dev/ugen1.1"].complete_delays_us = {8000, 0, 8000, 0};
        fake::FakeDev trigger;
        trigger.node = "/dev/ugen1.3"; // Node-set change forces idle-node refresh.
        fake::devs[trigger.node] = trigger;
    }
    fake::clock_ceiling_us = 13700000;
    assert(wait_until_deadline([] {
        usb_headset_device snap[3]{};
        unsigned count = usb_headset_devices(snap, 3);
        return count >= 2 && snap[0].can_play;
    }));
    g_stop = true;
    pthread_join(th, nullptr);
}

static void test_r14_10_unplug_during_close()
{
    // End-to-end R14-10: remove a kernel-free device node while its stream is in
    // closing=true (paused inside USB_FS_STOP for slot 0). Worker's scan must still
    // set gone=true while cleanup_deadline has not expired so close_device() skips
    // all remaining cleanup ioctls (USB_FS_STOP slots 1..3, USB_FS_CLOSE,
    // USB_FS_UNINIT, USB_SET_ALTINTERFACE) on the unplugged fd.
    fake::reset();
    reset_driver_globals();
    fake::pace_usleep = true;
    // Cap virtual clock at 8.2 s so worker discovers & spawns the stream at 8.0 s
    // without advancing to next_policy (8.5 s) or tripping pump's 500 ms stall
    // guard while Stream::run completes open_device() and becomes ready.
    fake::clock_ceiling_us = 8200000u;
    bool in_stop = false;
    bool release_stop = false;
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::prefs["usb_headset"] = USB_AUDIO_AUTOMATIC;
        fake::FakeDev dev;
        dev.node = "/dev/ugen1.4";
        dev.bcd_usb = 0x0110; // Full speed, skips measure_speed
        dev.config_desc = make_fu_playback_desc();
        dev.on_fs_stop = [&] {
            std::unique_lock<std::mutex> lk(fake::mu);
            if (!in_stop) {
                in_stop = true;
                fake::cv.notify_all();
                bool released = fake::cv.wait_for(lk, std::chrono::seconds(5), [&] { return release_stop; });
                assert(released);
                (void)released;
            }
        };
        fake::devs[dev.node] = dev;
    }
    pthread_t th;
    assert(pthread_create(&th, nullptr, worker, nullptr) == 0);
    // Wait until sync_owner() acquires VAU_EXT_USB, proving Stream::run finished
    // open_device() (all 4 slots opened/started) and set stream->ready=true.
    assert(wait_for_fake([&] { return fake::ext_acquired.load(); }));
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::prefs["usb_headset"] = USB_AUDIO_OFF;
        // Advance past next_policy (8.5 s) so worker stops the stream, but stay
        // before next_scan (9.0 s) so the removal scan happens only after erase.
        fake::clock_ceiling_us = 8600000u;
    }
    // Wait until close_device() has entered USB_FS_STOP (stream->closing == true).
    assert(wait_for_fake([&] { return in_stop; }));
    unsigned empty_before = 0;
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        empty_before = fake::empty_opendir_calls.load();
        // Physically remove the node while closing=true and handback_enumerating=false.
        fake::devs.erase("/dev/ugen1.4");
        // Allow worker to reach next_scan (9.0 s) while staying well under
        // close_device()'s 2 s cleanup_deadline (>= 10.5 s).
        fake::clock_ceiling_us = 9500000u;
    }
    // Wait until worker completes its post-removal scan and reaches usleep().
    assert(wait_for_fake([&] { return fake::post_empty_scan_sleeps.load() > empty_before; }));
    // Confirm cleanup_deadline (>= 10500 ms) has NOT expired; only stream->gone can
    // stop close_device() from issuing further ioctls on the unplugged fd.
    assert(fake::now_us.load() <= 9500000u);
    unsigned stops_before = fake::fs_stop_calls.load();
    unsigned closes_before = fake::fs_close_calls.load();
    unsigned uninits_before = fake::fs_uninit_calls.load();
    unsigned alts_before = fake::set_alt_calls.load();
    unsigned gone_ioctls_before = fake::gone_dev_ioctls.load();
    assert(stops_before == 1u);
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        release_stop = true;
        fake::clock_ceiling_us = UINT64_MAX;
    }
    fake::cv.notify_all();
    assert(wait_until_deadline([] { return usb_headset_devices(nullptr, 0) == 0; }));
    // Because worker marked stream->gone=true despite closing=true, close_device()
    // skipped USB_FS_STOP(1..3), USB_FS_CLOSE, USB_FS_UNINIT, and USB_SET_ALTINTERFACE.
    assert(fake::fs_stop_calls.load() == stops_before);
    assert(fake::fs_close_calls.load() == closes_before);
    assert(fake::fs_uninit_calls.load() == uninits_before);
    assert(fake::set_alt_calls.load() == alts_before);
    assert(fake::gone_dev_ioctls.load() == gone_ioctls_before);
    g_stop = true;
    pthread_join(th, nullptr);

    // Also verify leased handback DOES set handback_enumerating=true before USB_DEVICEENUMERATE.
    fake::reset();
    reset_driver_globals();
    bool saw_enumerating_flag = false;
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::FakeDev dev;
        dev.node = "/dev/ugen1.4";
        dev.bcd_usb = 0x0110;
        dev.config_desc = make_fu_playback_desc();
        fake::devs[dev.node] = dev;
    }
    Device d;
    bool busy = false;
    assert(inspect("/dev/ugen1.4", d, busy));
    Stream ls;
    ls.device = d.status;
    ls.identity = d;
    ls.formats = d.desc;
    ls.fd = fake_open("/dev/ugen1.4", O_RDWR);
    ls.leased = true;
    ls.detached[0] = true;
    ls.rescue_slot = g_rescue.reserve();
    int idx0 = 0;
    assert(g_rescue.detach(ls.rescue_slot, ls.fd, &idx0) == 0);
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::devs["/dev/ugen1.4"].on_device_enumerate = [&] {
            std::lock_guard<std::mutex> glock(g_mutex);
            saw_enumerating_flag = ls.handback_enumerating;
        };
    }
    ls.close_device();
    assert(saw_enumerating_flag && ls.handback_enumerating);

    // And if a leased stream is marked gone before USB_DEVICEENUMERATE, close_device()
    // must skip USB_DEVICEENUMERATE and leave handback_enumerating=false.
    fake::reset();
    reset_driver_globals();
    bool enum_called = false;
    {
        std::lock_guard<std::mutex> lock(fake::mu);
        fake::FakeDev dev;
        dev.node = "/dev/ugen1.4";
        dev.bcd_usb = 0x0110;
        dev.config_desc = make_fu_playback_desc();
        dev.on_device_enumerate = [&] { enum_called = true; };
        fake::devs[dev.node] = dev;
    }
    assert(inspect("/dev/ugen1.4", d, busy));
    Stream ls2;
    ls2.device = d.status;
    ls2.identity = d;
    ls2.formats = d.desc;
    ls2.fd = fake_open("/dev/ugen1.4", O_RDWR);
    ls2.leased = true;
    ls2.detached[0] = true;
    ls2.gone = true;
    ls2.rescue_slot = g_rescue.reserve();
    assert(g_rescue.detach(ls2.rescue_slot, ls2.fd, &idx0) == 0);
    ls2.close_device();
    assert(!enum_called && !ls2.handback_enumerating);
}

int main()
{
    test_r2_3_choices_now();
    test_r2_7_probe_node_unlocked();
    test_r2_12_prefs_loaded_gate();
    test_r2_13_deadline_and_handback_timer();
    test_r2_16_r2_17_reselection_and_interval4();
    test_r2_18_handback_all_detached_and_deadline();
    test_r2_19_state_restoration();
    test_r2_22_clock_selector_fallback_and_restore();
    test_w4_b7_controls();
    test_r2_23_measure_speed_stall();
    test_r2_24_stale_game_audio_reselection();
    test_exhausted_connection_check();
    test_r2_25_r2_8_worker_discovery();
    test_all_fu_diagnostics();
    test_known_idle_busy_retry();
    test_measured_capture_only_selection();
    test_r14_10_unplug_during_close();
    std::puts("PASS: USB headset driver host tests (R2-3, R2-6, R2-7, R2-8, R2-12, R2-13, R2-16, R2-17, R2-18, R2-19, R14-10, R2-22, R2-23, R2-24, R2-25)");
    return 0;
}
