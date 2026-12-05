// SPDX-License-Identifier: AGPL-3.0-or-later
// Reusable USB runtime derived from hardware-verified DS5 duplex/hotplug probes.
#include <dev/usb/usb.h>
#include <dev/usb/usb_ioctl.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include "ds5_usb_pcm.h"
#include "ds5_usb_owner.h"
#include "ds5_usb_identity.h"

#define FRAMES 16u
#define MIC_PACKET 196u
#define OUTPUT_PACKET 384u
#define SLOTS 6u
#define HID_IN 4u
#define HID_OUT 5u

extern int32_t sceKernelSendNotificationRequest(int, void *, size_t, int);
static atomic_int g_stop;
static atomic_int rescue_fd = -1; // the device while its system drivers are detached
// The plug time (USB_GET_PLUGTIME) of the pad last handed back by re-enumerating, 0 none;
// a replug makes a new device with a new one. plug_unknown: the console would not say.
static atomic_uint handed_plug;
static atomic_int plug_unknown;
static atomic_int handback_verified = 1;
static ds5_usb_identity owned_identity;
static atomic_flag running = ATOMIC_FLAG_INIT;
static struct {
    ds5_usb_config config;
    ds5_usb_callbacks callbacks;
    void *user;
    struct usb_fs_endpoint eps[SLOTS];
    uint8_t data[SLOTS][FRAMES][OUTPUT_PACKET];
    void *pointers[SLOTS][FRAMES];
    uint32_t lengths[SLOTS][FRAMES];
    int busy[SLOTS];
    int headphones, observed, muted, route_dirty, sent_headphones, sent_muted, applied, initial;
    int headset_mic, observed_mic, notified_headphones;
    uint8_t previous_buttons;
    uint64_t jack_changed, last[SLOTS];
    unsigned mic_transfers, output_transfers, hid_reports, handoffs;
    uint64_t input_frames, output_frames, nonzero, headphone_frames, speaker_frames, clipped_input, silence_frames;
    unsigned input_peak, output_peak;
    double input_squares;
} g;

static uint64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

__attribute__((format(printf, 1, 2))) static void log_line(const char *fmt, ...)
{
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (g.callbacks.log)
        g.callbacks.log(g.user, line);
    else
        fprintf(stderr, "[ds5-usb] %s\n", line);
}

static void notify(const char *message)
{
    if (!g.config.notifications)
        return;
    struct { char reserved[45]; char message[3075]; } request = {0};
    snprintf(request.message, sizeof request.message, "%s", message);
    log_line("notification rc %d: %s", sceKernelSendNotificationRequest(0, &request, sizeof request, 0), message);
}



static int read_identity(int fd, const struct usb_device_descriptor *d, ds5_usb_identity *id)
{
    *id = (ds5_usb_identity){0};
    ds5_usb_identity candidate = {0};
    memcpy(candidate.vid, d->idVendor, 2);
    memcpy(candidate.pid, d->idProduct, 2);
    if (!d->iSerialNumber)
        return -1;
    struct usb_ctl_request request = {.ucr_data = candidate.serial};
    request.ucr_request.bmRequestType = 0x80;
    request.ucr_request.bRequest = 6;
    USETW(request.ucr_request.wValue, 0x0300 | d->iSerialNumber);
    USETW(request.ucr_request.wIndex, 0x0409);
    USETW(request.ucr_request.wLength, 2);
    if (ioctl(fd, USB_DO_REQUEST, &request) || request.ucr_actlen != 2 ||
        !ds5_usb_identity_valid(&candidate))
        return -1;
    unsigned length = candidate.serial[0];
    USETW(request.ucr_request.wLength, length);
    if (ioctl(fd, USB_DO_REQUEST, &request) || request.ucr_actlen != length ||
        candidate.serial[0] != length || !ds5_usb_identity_valid(&candidate))
        return -1;
    *id = candidate;
    return 0;
}

#define IDENTITY_PATH DS5_USB_OWNER_DIR "/ds5-usb.identity"
static int save_identity(void)
{
    FILE *f = fopen(IDENTITY_PATH ".tmp", "wb");
    if (!f)
        return -1;
    int ok = fwrite(&owned_identity, sizeof owned_identity, 1, f) == 1;
    if (fflush(f) || fsync(fileno(f)))
        ok = 0;
    if (fclose(f))
        ok = 0;
    if (ok && rename(IDENTITY_PATH ".tmp", IDENTITY_PATH) == 0)
        return 0;
    unlink(IDENTITY_PATH ".tmp");
    return -1;
}

static int load_identity(ds5_usb_identity *id)
{
    *id = (ds5_usb_identity){0};
    FILE *f = fopen(IDENTITY_PATH, "rb");
    if (!f)
        return -1;
    int ok = fread(id, sizeof *id, 1, f) == 1 && fgetc(f) == EOF && !ferror(f) &&
             ds5_usb_identity_valid(id);
    if (fclose(f))
        ok = 0;
    if (!ok)
        *id = (ds5_usb_identity){0};
    return ok ? 0 : -1;
}

// quiet: a look from another thread, not the owner's (no log, no stop).
static int scan(int quiet, const ds5_usb_identity *expected)
{
    for (int bus = 0; bus < 8 && (quiet || !g_stop); bus++)
        for (int unit = 1; unit < 16 && (quiet || !g_stop); unit++) {
            char path[32];
            snprintf(path, sizeof path, "/dev/ugen%d.%d", bus, unit);
            int fd = open(path, O_RDWR | O_NONBLOCK);
            if (fd < 0)
                continue;
            struct usb_device_descriptor d = {0};
            if (!ioctl(fd, USB_GET_DEVICE_DESC, &d) && UGETW(d.idVendor) == 0x054c &&
                (UGETW(d.idProduct) == 0x0ce6 || UGETW(d.idProduct) == 0x0df2)) {
                if (expected) {
                    ds5_usb_identity candidate;
                    if (read_identity(fd, &d, &candidate) ||
                        !ds5_usb_identity_equal(expected, &candidate)) {
                        close(fd);
                        continue;
                    }
                }
                if (!quiet)
                    log_line("selected %s VID:PID %04x:%04x", path, UGETW(d.idVendor), UGETW(d.idProduct));
                return fd;
            }
            close(fd);
        }
    return -1;
}

// Prefer the saved pad, but an absent/swapped pad or failed EP0 serial read
// must never prevent the legacy recovery attempt on the first matching pad.
// allow_fallback = 0 while the handed-back pad may still be re-enumerating.
static int scan_handback(int allow_fallback)
{
    int known = ds5_usb_identity_valid(&owned_identity);
    int fd = scan(1, known ? &owned_identity : NULL);
    if (fd < 0 && known && allow_fallback) {
        log_line("saved controller identity unavailable; falling back to first matching controller");
        owned_identity = (ds5_usb_identity){0};
        if (unlink(IDENTITY_PATH) && errno != ENOENT)
            log_line("could not remove stale controller identity errno %d", errno);
        fd = scan(1, NULL);
    }
    return fd;
}

static int discover(int fd, struct ds5_mic_format formats[2], int *hid, uint8_t endpoints[2])
{
    int config = 0;
    uint8_t data[4096];
    if (ioctl(fd, USB_GET_CONFIG, &config) || config < 0 || config >= 255)
        return -1;
    struct usb_gen_descriptor d = {.ugd_data = data, .ugd_maxlen = sizeof data,
                                   .ugd_config_index = (uint8_t)config};
    if (ioctl(fd, USB_GET_FULL_DESC, &d) || ds5_audio_find(data, d.ugd_actlen, &formats[0], 2, 1) != 1 ||
        ds5_audio_find(data, d.ugd_actlen, &formats[1], 4, 0) != 1 ||
        formats[0].packet_bytes != MIC_PACKET || formats[0].control_index != formats[1].control_index)
        return -1;
    int index = -1, previous = -1, is_hid = 0, intervals[2] = {0};
    *hid = -1;
    for (size_t off = 9; off < d.ugd_actlen; off += data[off]) {
        const uint8_t *p = data + off;
        if (p[1] == 4) {
            if (p[2] != previous) {
                index++;
                previous = p[2];
            }
            is_hid = p[5] == 3 && p[3] == 0;
        } else if (p[1] == 5 && p[0] >= 7) {
            for (unsigned n = 0; n < 2; n++)
                if (index == formats[n].interface_index && p[2] == formats[n].endpoint)
                    intervals[n] = p[6];
            if (is_hid && (p[3] & 3) == 3 && ds5_le16(p + 4) >= 64) {
                *hid = index;
                endpoints[(p[2] & 0x80) ? 0 : 1] = p[2];
            }
        }
    }
    if (*hid < 0 || !endpoints[0] || !endpoints[1] || intervals[0] != 4 || intervals[1] != 4)
        return -1;
    for (unsigned n = 0; n < 2; n++)
        log_line("%s: interface %u alt-index %u endpoint %02x packet %u", n ? "output" : "mic",
                 formats[n].interface_index, formats[n].alt_index, formats[n].endpoint, formats[n].packet_bytes);
    log_line("HID index %d IN %02x OUT %02x", *hid, endpoints[0], endpoints[1]);
    return 0;
}

static int submit(int fd, unsigned slot)
{
    unsigned frames = slot < HID_IN ? FRAMES : 1;
    uint32_t bytes = slot < 2 ? MIC_PACKET : slot < 4 ? OUTPUT_PACKET : slot == HID_IN ? 64 : 63;
    for (unsigned f = 0; f < frames; f++) {
        g.pointers[slot][f] = g.data[slot][f];
        g.lengths[slot][f] = bytes;
    }
    g.eps[slot] = (struct usb_fs_endpoint){.ppBuffer = g.pointers[slot], .pLength = g.lengths[slot],
        .nFrames = frames, .timeout = 250,
        .flags = slot < 2 || slot == HID_IN ? USB_FS_FLAG_SINGLE_SHORT_OK | USB_FS_FLAG_MULTI_SHORT_OK : 0};
    struct usb_fs_start start = {.ep_index = (uint8_t)slot};
    if (ioctl(fd, USB_FS_START, &start)) {
        log_line("submit slot %u errno %d", slot, errno);
        return -1;
    }
    g.busy[slot] = 1;
    g.last[slot] = now_ms();
    return 0;
}

static int submit_route(int fd)
{
    if (g.busy[HID_OUT] || !g.route_dirty)
        return 0;
    ds5_usb_route_report_mic(g.data[HID_OUT][0], &g.config, g.headphones, g.muted, g.headset_mic);
    g.sent_headphones = g.headphones;
    g.sent_muted = g.muted;
    g.route_dirty = 0;
    log_line("route requested: %s mic %s (%s)", g.headphones ? "headphones" : "silent (no verified headset)",
             g.muted ? "muted" : "live",
             g.headset_mic ? "headset mic detected, built-in mic not forced" : "built-in mic forced");
    return submit(fd, HID_OUT);
}

static void complete_route(int initial)
{
    // The completed request predates a route change. Keep the pending state,
    // counters and observers untouched until the replacement request completes.
    if (g.route_dirty)
        return;
    g.applied = g.sent_headphones;
    if (!initial && g.notified_headphones != g.sent_headphones) {
        g.handoffs++;
        notify(g.sent_headphones ? "DS5 audio moved to headphones."
                                 : "DS5 headphones unplugged; playback silenced.");
    }
    g.notified_headphones = g.sent_headphones;
    log_line("route applied: %s mic %s", g.sent_headphones ? "headphones" : "silent (no verified headset)",
             g.sent_muted ? "muted" : "live");
    if (g.callbacks.route)
        g.callbacks.route(g.user, g.sent_headphones, g.sent_muted);
}

static void process_hid(void)
{
    ds5_usb_controller controller;
    if (!ds5_usb_parse_controller(g.data[HID_IN][0], g.lengths[HID_IN][0], &controller))
        return;
    if (g.callbacks.controller)
        g.callbacks.controller(g.user, &controller, g.data[HID_IN][0]);
    int hp = !!(g.data[HID_IN][0][54] & 1);
    int hs = !!(g.data[HID_IN][0][54] & 2); // the plugged headset has a mic
    int muted = !!(g.data[HID_IN][0][54] & 4);
    uint8_t buttons = g.data[HID_IN][0][10];
    g.hid_reports++;
    if (g.initial) {
        g.headphones = g.observed = hp;
        g.headset_mic = g.observed_mic = hs;
        g.muted = muted;
        g.previous_buttons = buttons;
        g.jack_changed = now_ms();
        g.initial = 0;
        g.route_dirty = 1;
        log_line("initial HID status %02x headphones %d mic-muted %d", g.data[HID_IN][0][54], hp, muted);
        return;
    }
    if ((buttons & 4) && !(g.previous_buttons & 4)) {
        g.muted = !g.muted;
        g.route_dirty = 1;
        log_line("mute button: mic %s", g.muted ? "muted" : "live");
    }
    if (g.config.stop_on_ps && (buttons & 1) && !(g.previous_buttons & 1))
        g_stop = 1;
    g.previous_buttons = buttons;
    if (!hp && g.observed) {
        g.headphones = 0;
        g.applied = -1;
        g.route_dirty = 1;
    }
    if (hp != g.observed) {
        g.observed = hp;
        g.jack_changed = now_ms();
        log_line("jack observed: status %02x headphones %d", g.data[HID_IN][0][54], hp);
    }
    if (hs != g.observed_mic) {
        g.observed_mic = hs;
        g.jack_changed = now_ms();
        log_line("headset mic observed: status %02x headset mic %d", g.data[HID_IN][0][54], hs);
    }
    if ((g.observed != g.headphones || g.observed_mic != g.headset_mic) &&
        now_ms() - g.jack_changed >= 100) {
        g.headphones = g.observed;
        g.headset_mic = g.observed_mic;
        g.applied = -1;
        g.route_dirty = 1;
    }
}

static int process_mic(unsigned slot)
{
    if (g.eps[slot].aFrames > FRAMES)
        return -1;
    int16_t mono[DS5_USB_MAX_MIC_FRAMES];
    size_t count = 0;
    g.mic_transfers++;
    for (unsigned f = 0; f < g.eps[slot].aFrames; f++) {
        uint32_t bytes = g.lengths[slot][f];
        if (bytes > MIC_PACKET || bytes % 4)
            return -1;
        for (unsigned off = 0; off < bytes; off += 4) {
            int left = ds5_usb_sample(g.data[slot][f] + off);
            int right = ds5_usb_sample(g.data[slot][f] + off + 2);
            g.clipped_input += left == 32767 || left == -32768 || right == 32767 || right == -32768;
            int value = (left + right) / 2;
            unsigned magnitude = (unsigned)(value < 0 ? -value : value);
            if (magnitude > g.input_peak)
                g.input_peak = magnitude;
            g.input_squares += (double)value * value;
            g.nonzero += value != 0;
            g.input_frames++;
            mono[count++] = (int16_t)(g.muted ? 0 : value);
        }
    }
    if (count && g.callbacks.microphone)
        g.callbacks.microphone(g.user, mono, count, g.muted);
    return 0;
}

static int submit_output(int fd, unsigned slot)
{
    int headphones = ds5_usb_headphone_playback(g.config.audio_only, g.initial,
                                               g.observed, g.headphones,
                                               g.route_dirty || g.busy[HID_OUT] ? -1 : g.applied);
    int16_t stereo[2 * DS5_USB_OUTPUT_FRAMES] = {0};
    size_t supplied = g.callbacks.playback ? g.callbacks.playback(g.user, stereo, DS5_USB_OUTPUT_FRAMES) : 0;
    if (supplied > DS5_USB_OUTPUT_FRAMES)
        return -1;
    // Only declared frames may be used, even if a callback touched its whole buffer.
    memset(stereo + 2 * supplied, 0, (DS5_USB_OUTPUT_FRAMES - supplied) * 2 * sizeof *stereo);
    g.silence_frames += headphones ? DS5_USB_OUTPUT_FRAMES - supplied : DS5_USB_OUTPUT_FRAMES;
    uint32_t gain = g.config.headphone_gain_q15;
    for (unsigned f = 0; f < FRAMES; f++) {
        ds5_usb_output_packet(g.data[slot][f], stereo + f * 96, headphones, gain);
        for (unsigned s = 0; s < 48; s++)
            for (unsigned ch = 0; ch < 2; ch++) {
                int value = ds5_usb_sample(g.data[slot][f] + s * 8 + ch * 2);
                unsigned magnitude = (unsigned)(value < 0 ? -value : value);
                if (magnitude > g.output_peak)
                    g.output_peak = magnitude;
            }
    }
    if (headphones)
        g.headphone_frames += FRAMES * 48;

    return submit(fd, slot);
}

static int complete_one(int fd, unsigned *slot)
{
    struct usb_fs_complete complete = {0};
    if (ioctl(fd, USB_FS_COMPLETE, &complete))
        return errno == EBUSY || errno == EINTR ? 0 : -1;
    *slot = complete.ep_index;
    if (*slot >= SLOTS || !g.busy[*slot]) {
        log_line("bad completion slot %u", *slot);
        return -1;
    }
    if (g.eps[*slot].status) { // one failed transfer: the caller may drop it and go on
        log_line("transfer error slot %u status %d", *slot, g.eps[*slot].status);
        g.busy[*slot] = 0;
        g.last[*slot] = now_ms();
        return 2;
    }
    g.busy[*slot] = 0;
    g.last[*slot] = now_ms();
    return 1;
}

// Handback status survives worker exit. Rename keeps API readers off partial writes.
static int save_handback(int verified)
{
    const char *path = DS5_USB_OWNER_DIR "/" DS5_USB_HANDBACK;
    const char *temporary = DS5_USB_OWNER_DIR "/" DS5_USB_HANDBACK ".tmp";
    FILE *f = fopen(temporary, "w");
    if (!f) {
        log_line("could not open USB handback status errno %d", errno);
        return -1;
    }
    int ok = fprintf(f, "%u %d %d\n", atomic_load(&handed_plug),
                     atomic_load(&plug_unknown), verified) > 0;
    if (fflush(f) || fsync(fileno(f)))
        ok = 0;
    if (fclose(f))
        ok = 0;
    if (ok && rename(temporary, path) == 0)
        return 0;
    unlink(temporary);
    log_line("could not persist USB handback status errno %d", errno);
    return -1;
}

// A successful reset request is insufficient: reopen and verify the system HID driver.
static int verify_handback(void)
{
    for (int attempt = 0; attempt < 20; ++attempt) {
        usleep(100000);
        // The owned pad drops off the bus while it re-enumerates; only the last
        // attempts may settle for another matching pad.
        int fd = scan_handback(attempt >= 15);
        if (fd < 0)
            continue;
        struct ds5_mic_format formats[2];
        uint8_t endpoints[2] = {0};
        int hid = -1;
        int verified = !discover(fd, formats, &hid, endpoints) &&
                       !ioctl(fd, USB_IFACE_DRIVER_ACTIVE, &hid);
        if (verified) {
            uint32_t plugged = 0;
            int unknown = ioctl(fd, USB_GET_PLUGTIME, &plugged) != 0;
            atomic_store(&handed_plug, plugged ? plugged : 1);
            atomic_store(&plug_unknown, unknown);
        }
        close(fd);
        if (verified)
            return 0;
    }
    return -1;
}

static int restore_controller(int fd, int hid, int saved_config)
{
#ifndef DS5_USB_RESTORE_CONFIG
    (void)hid;
    (void)saved_config;
#endif
    int rc = -1;
#ifdef DS5_USB_RESTORE_CONFIG
    /* Opt-in controller worker handback. FreeBSD 11 usb_generic.c's driver-detach
     * path inhibits attachment until the next set-configuration event.
     * Reapply only this device's saved index, then verify HID driver state.
     * Verified with the USB worker on FW 13.00; retain the reset fallback.
     * https://github.com/freebsd/freebsd-src/blob/releng/11.0/sys/dev/usb/usb_generic.c */
    if (saved_config >= 0) {
#if DS5_USB_RESTORE_CONFIG >= 2
        /* Reapplying the current index can be a no-op in FreeBSD. A
         * distinct unconfigured state forces an actual configuration
         * transition. Only this already-owned controller is affected. */
        int unconfigured = USB_UNCONFIG_INDEX;
        int unconfig_rc = ioctl(fd, USB_SET_CONFIG, &unconfigured);
        log_line("handback unconfigure rc %d errno %d", unconfig_rc,
                 unconfig_rc ? errno : 0);
        if (!unconfig_rc) {
            for (int attempt = 0; attempt < 10; ++attempt) {
                int current = -1;
                if (!ioctl(fd, USB_GET_CONFIG, &current) && current == USB_UNCONFIG_INDEX) {
                    log_line("handback unconfigured state confirmed");
                    break;
                }
                usleep(100000);
            }
        }
#endif
        int reset_rc = ioctl(fd, USB_SET_CONFIG, &saved_config);
        log_line("handback restore config index %d rc %d errno %d",
                 saved_config, reset_rc, reset_rc ? errno : 0);
        if (!reset_rc) {
            for (int attempt = 0; attempt < 10; ++attempt) {
                int iface = hid;
                if (!ioctl(fd, USB_IFACE_DRIVER_ACTIVE, &iface)) {
                    rc = 0;
                    log_line("handback HID driver reattached; press PS to wake controller");
                    break;
                }
                usleep(100000);
            }
        }
        if (rc)
            log_line("handback restore not verified; using re-enumeration fallback");
    }
#endif
    for (int i = 0; i < 3 && rc; i++) {
        int zero = 0;
        if (i)
            usleep(200000);
        rc = ioctl(fd, USB_DEVICEENUMERATE, &zero);
        log_line("re-enumerate rc %d errno %d", rc, rc ? errno : 0);
    }
    int verified = rc == 0 && verify_handback() == 0;
    if (save_handback(verified))
        verified = 0; // Keep the marker if the core cannot learn the worker's reset.
    atomic_store(&handback_verified, verified);
    log_line("handback verified=%d", verified);
    return verified ? 0 : -1;
}

static int run_usb(void)
{
    int fd = -1, result = 1, detached = 0, initialized = 0, hid = -1, detaching = 0;
#ifdef DS5_USB_RESTORE_CONFIG
    int saved_config = -1;
#endif
    unsigned changed = 0, opened = 0;
    struct ds5_mic_format formats[2];
    struct usb_alt_interface old[2];
    uint8_t hid_ep[2] = {0};
    log_line("start: DS5 USB controller + full-duplex audio; duration %u ms", g.config.duration_ms);
    log_line("gain: mic %02x headphones %02x speaker %02x, Q15 headphone/speaker %u/%u",
             g.config.mic_volume, g.config.headphone_volume, g.config.speaker_volume,
             g.config.headphone_gain_q15, g.config.speaker_gain_q15);
    fd = scan(0, NULL);
    if (fd < 0 || discover(fd, formats, &hid, hid_ep))
        goto cleanup;
#ifdef DS5_USB_RESTORE_CONFIG
    if (ioctl(fd, USB_GET_CONFIG, &saved_config) || saved_config < 0 || saved_config >= 255)
        goto cleanup;
#endif
    for (unsigned n = 0; n < 2; n++) {
        old[n] = (struct usb_alt_interface){.uai_interface_index = formats[n].interface_index};
        if (ioctl(fd, USB_GET_ALTINTERFACE, &old[n]))
            goto cleanup;
    }
    struct usb_device_descriptor identity_desc = {0};
    owned_identity = (ds5_usb_identity){0};
    if (ioctl(fd, USB_GET_DEVICE_DESC, &identity_desc) ||
        read_identity(fd, &identity_desc, &owned_identity)) {
        owned_identity = (ds5_usb_identity){0};
        log_line("controller serial unavailable; continuing USB takeover without identity");
    }
    // Save an unknown record too, so an older controller's identity cannot leak
    // into this takeover. Identity improves matching but must never gate Go Live.
    if (save_identity()) {
        owned_identity = (ds5_usb_identity){0};
        if (unlink(IDENTITY_PATH) && errno != ENOENT)
            log_line("could not remove stale controller identity errno %d", errno);
        log_line("cannot persist controller identity; continuing USB takeover without identity");
    }
    atomic_store(&handback_verified, 0);
    detaching = 1; // from here a failure may leave the pad detached (or find it so after a crash)
    if (formats[0].control_index != 255) {
        int parent = formats[0].control_index;
        int active = ioctl(fd, USB_IFACE_DRIVER_ACTIVE, &parent);
        if (active && errno != ENXIO)
            goto cleanup;
        if (!active) {
            if (ioctl(fd, USB_IFACE_DRIVER_DETACH, &parent))
                goto cleanup;
            detached = 1;
        }
    }
    for (unsigned n = 0; n < 2; n++) {
        int iface = formats[n].interface_index;
        if (ioctl(fd, USB_IFACE_DRIVER_DETACH, &iface))
            goto cleanup;
        detached = 1;
    }
    if (!g.config.audio_only && ioctl(fd, USB_IFACE_DRIVER_DETACH, &hid))
        goto cleanup;
    if (!g.config.audio_only)
        atomic_store(&rescue_fd, fd); // audio-only: re-enumerating would drop the buttons too
    for (unsigned n = 0; n < 2; n++) {
        struct usb_alt_interface alt = {.uai_interface_index = formats[n].interface_index,
                                        .uai_alt_index = formats[n].alt_index};
        if (ioctl(fd, USB_SET_ALTINTERFACE, &alt))
            goto cleanup;
        changed++;
    }
    struct usb_fs_init init = {.pEndpoints = g.eps, .ep_index_max = SLOTS};
    if (ioctl(fd, USB_FS_INIT, &init))
        goto cleanup;
    initialized = 1;
    const unsigned slots = g.config.audio_only ? HID_IN : SLOTS;
    for (unsigned slot = 0; slot < slots; slot++) {
        struct usb_fs_open op = {.ep_index = (uint8_t)slot,
            .ep_no = slot < 2 ? formats[0].endpoint : slot < 4 ? formats[1].endpoint : hid_ep[slot - 4],
            .max_frames = slot < HID_IN ? FRAMES : 1,
            .max_bufsize = slot < 2 ? FRAMES * MIC_PACKET : slot < 4 ? FRAMES * OUTPUT_PACKET : 64};
        if (ioctl(fd, USB_FS_OPEN, &op)) {
            log_line("open slot %u failed errno %d", slot, errno);
            goto cleanup;
        }
        opened++;
        uint32_t minimum = slot < 2 ? MIC_PACKET : slot < 4 ? OUTPUT_PACKET : 64;
        if (op.max_frames < (slot < HID_IN ? FRAMES : 1) || op.max_packet_length < minimum ||
            op.max_bufsize < (slot < HID_IN ? FRAMES * minimum : minimum))
            goto cleanup;
        log_line("slot %u endpoint %02x opened: packet %u frames %u", slot, op.ep_no,
                 op.max_packet_length, (unsigned)op.max_frames);
    }
    if (g.config.audio_only) {
        g.initial = 0;
        g.applied = -1; // No HID jack evidence: microphone only, playback stays silent.
    } else if (submit(fd, HID_IN))
        goto cleanup;
    uint64_t deadline = now_ms() + 1000;
    while (!g.config.audio_only && g.initial && !g_stop && now_ms() < deadline) {
        unsigned slot;
        int rc = complete_one(fd, &slot);
        if (rc < 0 || rc == 2 || (rc && slot != HID_IN))
            goto cleanup;
        if (rc)
            process_hid();
        else
            usleep(1000);
    }
    if (g.initial || g_stop || (!g.config.audio_only && submit_route(fd)))
        goto cleanup;
    deadline = now_ms() + 1000;
    while (g.busy[HID_OUT] && !g_stop && now_ms() < deadline) {
        unsigned slot;
        int rc = complete_one(fd, &slot);
        if (rc < 0 || rc == 2 || (rc && slot != HID_OUT))
            goto cleanup;
        if (rc) {
            if (g.eps[HID_OUT].aFrames != 1 || g.lengths[HID_OUT][0] != 63)
                goto cleanup;
            complete_route(1);
        } else {
            usleep(1000);
        }
    }
    if (g.busy[HID_OUT] || g_stop)
        goto cleanup;
    notify(g.muted ? "DS5 USB audio connected. Mic is muted; use mute button to enable."
                   : "DS5 USB audio connected. Headphone handoff active.");
    uint64_t start = now_ms(), last_log = start, err_since = start;
    unsigned errors = 0;
    for (unsigned slot = 0; slot < SLOTS; slot++)
        g.last[slot] = start;
    if ((!g.config.audio_only && submit(fd, HID_IN)) || submit(fd, 0) || submit(fd, 1) ||
        submit_output(fd, 2) || submit_output(fd, 3))
        goto cleanup;
    while (!g_stop && (!g.config.duration_ms || now_ms() - start < g.config.duration_ms)) {
        if (g.callbacks.service) {
            int action = g.callbacks.service(g.user);
            if (action < 0)
                goto cleanup;
            if (action > 0)
                break;
        }
        unsigned slot = 0;
        int rc = complete_one(fd, &slot);
        if (rc < 0)
            goto cleanup;
        if (rc == 2) { // a failed transfer: drop that frame and resubmit, up to 5 a second
            if (now_ms() - err_since >= 1000)
                err_since = now_ms(), errors = 0;
            if (++errors > 5)
                goto cleanup;
            if (slot < 2 || slot == HID_IN ? submit(fd, slot) : slot < 4 ? submit_output(fd, slot) : 0)
                goto cleanup;
            if (slot == HID_OUT)
                g.route_dirty = 1; // submit_route sends it again
            continue;
        }
        if (!rc) {
            usleep(1000);
        } else if (slot < 2) {
            if (process_mic(slot) || submit(fd, slot))
                goto cleanup;
        } else if (slot < 4) {
            if (g.eps[slot].aFrames != FRAMES)
                goto cleanup;
            for (unsigned f = 0; f < FRAMES; f++)
                if (g.lengths[slot][f] != OUTPUT_PACKET)
                    goto cleanup;
            g.output_transfers++;
            g.output_frames += FRAMES * 48;
            if (submit_output(fd, slot))
                goto cleanup;
        } else if (slot == HID_IN) {
            process_hid();
            if (submit(fd, HID_IN))
                goto cleanup;
        } else {
            if (g.eps[HID_OUT].aFrames != 1 || g.lengths[HID_OUT][0] != 63)
                goto cleanup;
            complete_route(0);
        }
        if (submit_route(fd))
            goto cleanup;
        for (unsigned n = 0; n < slots; n++)
            if (g.busy[n] && now_ms() - g.last[n] > 1000) {
                log_line("stalled slot %u", n);
                goto cleanup;
            }
        if (now_ms() - last_log >= 1000) {
            log_line("t=%us mic %u OUT %u HID %u route %s mute %d peak IN/OUT %u/%u silent-OUT %llu frames",
                (unsigned)((now_ms() - start) / 1000), g.mic_transfers, g.output_transfers, g.hid_reports,
                g.applied == 1 ? "headphones" : "silent (no verified headset)", g.muted, g.input_peak, g.output_peak,
                (unsigned long long)g.silence_frames);
            last_log = now_ms();
        }
    }
    result = 0;
    log_line("summary: IN %llu frames OUT %llu frames, mic transfers %u OUT transfers %u HID %u handoffs %u wall %llu ms",
             (unsigned long long)g.input_frames, (unsigned long long)g.output_frames,
             g.mic_transfers, g.output_transfers, g.hid_reports, g.handoffs,
             (unsigned long long)(now_ms() - start));
    log_line("levels: input RMS %.1f peak %u nonzero %llu output peak %u; routed headphone/speaker %llu/%llu frames",
        g.input_frames ? sqrt(g.input_squares / g.input_frames) : 0, g.input_peak,
        (unsigned long long)g.nonzero, g.output_peak, (unsigned long long)g.headphone_frames,
        (unsigned long long)g.speaker_frames);
    log_line("input full-scale stereo frames %llu", (unsigned long long)g.clipped_input);

cleanup:
    if (result)
        log_line("failure/interruption errno %d", errno);
    for (unsigned slot = 0; slot < opened; slot++) {
        struct usb_fs_stop stop = {.ep_index = (uint8_t)slot};
        struct usb_fs_close close_ep = {.ep_index = (uint8_t)slot};
        ioctl(fd, USB_FS_STOP, &stop);
        if (ioctl(fd, USB_FS_CLOSE, &close_ep))
            result = 1;
    }
    if (initialized) {
        struct usb_fs_uninit uninit = {0};
        if (ioctl(fd, USB_FS_UNINIT, &uninit))
            result = 1;
    }
    while (changed)
        if (ioctl(fd, USB_SET_ALTINTERFACE, &old[--changed]))
            result = 1;
    if (detached && g.config.audio_only) {
        // ponytail: the console's audio driver stays off this controller until it is
        // replugged; re-enumerating would disconnect the buttons too (press PS).
        log_line("audio released; the console's controller audio returns on replug");
    } else if (!g.config.audio_only && (detached || detaching) && fd >= 0) {
        // Also when a detach failed: the pad may have been left detached by a crash before.
        uint32_t plugged = 0;
        if (ioctl(fd, USB_GET_PLUGTIME, &plugged)) {
            log_line("plug time errno %d", errno);
            atomic_store(&plug_unknown, 1);
        } else {
            atomic_store(&handed_plug, plugged ? plugged : 1);
            atomic_store(&plug_unknown, 0); // it answered this time
        }
        int rc = restore_controller(fd, hid,
#ifdef DS5_USB_RESTORE_CONFIG
                                    saved_config
#else
                                    -1
#endif
        );
        if (rc)
            result = 2; // says replug below
    }
    atomic_store(&rescue_fd, -1);
    if (fd >= 0)
        close(fd);
    if (!g.config.audio_only)
        notify(result == 2 ? "The controller did not come back. Unplug it and plug it in again."
               : result ? "DS5 USB audio stopped with an error. Press PS to reconnect."
                        : "DS5 USB audio released. Press PS to reconnect controller.");
    log_line("done: result %d", result);
    return result ? DS5_USB_ERROR : DS5_USB_OK;
}

void ds5_usb_default_config(ds5_usb_config *config)
{
    if (!config)
        return;
    *config = (ds5_usb_config){.duration_ms = 60000, .headphone_gain_q15 = 16384,
        .speaker_gain_q15 = 32768, .mic_volume = 0x20, .headphone_volume = 0x7f,
        .speaker_volume = 0x64, .speaker_pre_gain = 2, .notifications = 1, .stop_on_ps = 0};
}

void ds5_usb_request_stop(void)
{
    atomic_store(&g_stop, 1);
}

int ds5_usb_replug_state(void)
{
    if (access(DS5_USB_OWNER_DIR "/" DS5_USB_TAKEN, F_OK) == 0)
        return 2; // Incomplete handback or recovery, including a crashed worker.
    FILE *f = fopen(DS5_USB_OWNER_DIR "/" DS5_USB_HANDBACK, "r");
    if (f) {
        unsigned plugged;
        int unknown, verified;
        if (fscanf(f, "%u %d %d", &plugged, &unknown, &verified) == 3) {
            atomic_store(&handed_plug, plugged);
            atomic_store(&plug_unknown, unknown || !verified);
        }
        fclose(f);
    }
    if (atomic_load(&plug_unknown))
        return 2;
    const uint32_t handed = atomic_load(&handed_plug);
    if (!handed)
        return 0;
    // Picker probes use a local identity; never race the USB owner's state.
    ds5_usb_identity identity;
    int known = load_identity(&identity) == 0;
    int fd = scan(1, known ? &identity : NULL);
    if (fd < 0)
        return 0; // not on USB: Go Live will not take it
    uint32_t now = 0;
    const int rc = ioctl(fd, USB_GET_PLUGTIME, &now);
    close(fd);
    if (rc)
        return 2;
    if ((now ? now : 1) == handed)
        return 1;
    atomic_store(&handed_plug, 0); // replugged since
    return 0;
}

int ds5_usb_present(void)
{
    const int fd = scan(1, NULL);
    if (fd < 0)
        return 0;
    close(fd);
    return 1;
}

void ds5_usb_rescue(void)
{
    int fd = atomic_exchange(&rescue_fd, -1);
    if (fd >= 0) {
        int zero = 0;
        ioctl(fd, USB_DEVICEENUMERATE, &zero);
    }
}

int ds5_usb_handback_verified(void)
{
    return atomic_load(&handback_verified);
}

int ds5_usb_recover(void)
{
    if (atomic_flag_test_and_set(&running))
        return DS5_USB_BUSY;
    // scan(1) ignores a stop flag left by a previous session in this process.
    atomic_store(&handback_verified, 0);
    if (load_identity(&owned_identity))
        log_line("USB recovery: identity unavailable; using first matching controller");
    int fd = scan_handback(1);
    int result = DS5_USB_ERROR;
    if (fd >= 0) {
        struct ds5_mic_format formats[2];
        uint8_t endpoints[2] = {0};
        int hid = -1, config = -1;
        (void)discover(fd, formats, &hid, endpoints);
        (void)ioctl(fd, USB_GET_CONFIG, &config);
        log_line("recovering abandoned USB controller");
        if (restore_controller(fd, hid, config) == 0)
            result = DS5_USB_OK;
        close(fd);
    } else {
        atomic_store(&plug_unknown, 1);
        (void)save_handback(0);
        log_line("USB recovery: controller unavailable; marker retained until recovery can verify it");
    }
    atomic_flag_clear(&running);
    return result;
}

int ds5_usb_run(const ds5_usb_config *config, const ds5_usb_callbacks *callbacks,
                void *user, ds5_usb_stats *stats)
{
    ds5_usb_config defaults;
    ds5_usb_default_config(&defaults);
    if (!config)
        config = &defaults;
    if (config->duration_ms > 3600000u || config->headphone_gain_q15 > 65536u ||
        config->speaker_gain_q15 > 65536u || config->mic_volume > 0x40 ||
        config->headphone_volume > 0x7f || config->speaker_volume > 0x64 || config->speaker_pre_gain > 7)
        return DS5_USB_BAD_CONFIG;
    if (atomic_flag_test_and_set(&running))
        return DS5_USB_BUSY;
    memset(&g, 0, sizeof g);
    atomic_store(&g_stop, 0);
    atomic_store(&handback_verified, 1); // No device touched yet.
    g.config = *config;
    if (callbacks)
        g.callbacks = *callbacks;
    g.user = user;
    g.applied = -1;
    g.notified_headphones = -1;
    g.initial = 1;
    int result = run_usb();
    if (stats)
        *stats = (ds5_usb_stats){.microphone_frames = g.input_frames,
            .playback_frames = g.output_frames, .controller_reports = g.hid_reports,
            .route_changes = g.handoffs, .playback_silence_frames = g.silence_frames,
            .input_full_scale_frames = g.clipped_input,
            .microphone_peak = g.input_peak, .playback_peak = g.output_peak};
    memset(&g.callbacks, 0, sizeof g.callbacks);
    g.user = NULL;
    atomic_flag_clear(&running);
    return result;
}
