// SPDX-License-Identifier: AGPL-3.0-or-later
// Pure UAC stream geometry, classification, and little-endian PCM conversion.
#pragma once
#include <errno.h>
#include <math.h>
#include "uac_desc.h"

#define USB_AUDIO_PACKETS 64u
#define USB_AUDIO_STRIDE 3072u // maximum bytes per HS service interval (3 x 1024)
#define USB_AUDIO_FRAMES 384u // 8 ms at 48 kHz, at either bus speed
#define USB_AUDIO_TRANSFERS 4u // per direction: 32 ms queued, 16 ms more than double buffering
#define USB_AUDIO_PRIME_FRAMES 2400u // 50 ms of game audio
#define USB_AUDIO_STALE_MS 100u // discard older retained game-audio records
#define USB_AUDIO_SETTLE_MS 10000u
#define USB_AUDIO_FADE_FRAMES 240u // 5 ms after startup or a gap
#define USB_AUDIO_MAX_STREAMS 8u // global cap including active, idle-leased, and closing streams

enum usb_audio_speed { USB_AUDIO_UNKNOWN, USB_AUDIO_FULL, USB_AUDIO_HIGH };
struct usb_audio_geometry { unsigned packets, samples, bytes; };

static inline int usb_audio_geometry(const struct uac_format *f, enum usb_audio_speed speed,
                                      struct usb_audio_geometry *g)
{
    unsigned per_second;
    if (speed == USB_AUDIO_HIGH && f->interval >= 1 && f->interval <= 4)
        per_second = 8000u >> (f->interval - 1);
    else if (speed == USB_AUDIO_FULL && f->interval == 1 && !(f->max_packet_size & 0xf800) &&
             f->packet_capacity <= 1023)
        per_second = 1000;
    else
        return 0;
    g->samples = 48000u / per_second;
    g->packets = per_second / 125u;
    g->bytes = g->samples * f->channels * f->subslot;
    return f->channels >= 1 && f->channels <= 2 && f->subslot >= 2 && f->subslot <= 4 &&
           f->bits >= 16 && f->bits <= f->subslot * 8 && g->bytes <= f->packet_capacity &&
           f->packet_capacity <= USB_AUDIO_STRIDE && g->packets <= USB_AUDIO_PACKETS &&
           g->samples * g->packets <= USB_AUDIO_FRAMES;
}

// Filter both playback and capture before scoring, including when bus speed is
// not measured yet. Asynchronous feedback exclusion applies to output only.
static inline int usb_audio_playback_usable(const struct uac_format *f, void *context)
{
    enum usb_audio_speed speed = *(const enum usb_audio_speed *)context;
    struct usb_audio_geometry g;
    if (!(f->endpoint & 0x80) && f->sync_type == 1 && f->feedback_endpoint) return 0;
    return speed == USB_AUDIO_UNKNOWN
        ? usb_audio_geometry(f, USB_AUDIO_FULL, &g) || usb_audio_geometry(f, USB_AUDIO_HIGH, &g)
        : usb_audio_geometry(f, speed, &g);
}

static inline int usb_audio_parse(const uint8_t *data, size_t size, struct uac_device *out,
                                  enum usb_audio_speed speed)
{
    return uac_parse_filtered(data, size, out, usb_audio_playback_usable, &speed);
}

struct usb_audio_game_state {
    unsigned playing, fade, high_frames, splice, splice_saved;
    float last[2], before[USB_AUDIO_FADE_FRAMES * 2];
};

// Ignore short capture bursts; sustained >80 ms queues are trimmed to 50 ms.
static inline unsigned usb_audio_game_trim(struct usb_audio_game_state *s, unsigned queued, unsigned frames)
{
    if (queued <= 3840 || !s->playing) { s->high_frames = 0; return 0; }
    s->high_frames += frames;
    if (s->high_frames < 4800) return 0;
    s->high_frames = 0;
    s->splice = USB_AUDIO_FADE_FRAMES;
    s->splice_saved = 0;
    for (unsigned i = 0; i < USB_AUDIO_FADE_FRAMES; i++)
        memcpy(s->before + 2*i, s->last, sizeof s->last);
    return queued - USB_AUDIO_PRIME_FRAMES;
}

// Preserve the next 5 ms before discarding the excess queue. This continues the
// old waveform while game_end fades in the new head, using the existing splice.
static inline void usb_audio_game_trim_save(struct usb_audio_game_state *s, const float *game, unsigned frames)
{
    unsigned left = USB_AUDIO_FADE_FRAMES - s->splice_saved;
    unsigned take = frames < left ? frames : left;
    memcpy(s->before + s->splice_saved * 2, game, take * 2 * sizeof *game);
    s->splice_saved += take;
}

static inline int usb_audio_game_begin(struct usb_audio_game_state *s, unsigned queued, int gap)
{
    if (gap) { s->playing = 0; s->fade = 0; s->high_frames = 0; s->splice = 0; }
    if (!s->playing && queued >= USB_AUDIO_PRIME_FRAMES) s->playing = 1;
    return s->playing;
}

static inline void usb_audio_game_end(struct usb_audio_game_state *s, float *game,
                                      unsigned frames, unsigned got)
{
    for (unsigned i = 0; i < got && s->fade < USB_AUDIO_FADE_FRAMES; i++) {
        float gain = (float)++s->fade / USB_AUDIO_FADE_FRAMES;
        game[2*i] *= gain;
        game[2*i+1] *= gain;
    }
    for (unsigned i = 0; i < got && s->splice; i++) {
        unsigned old = USB_AUDIO_FADE_FRAMES - s->splice;
        float gain = (float)(USB_AUDIO_FADE_FRAMES - --s->splice) / USB_AUDIO_FADE_FRAMES;
        for (unsigned ch = 0; ch < 2; ch++) game[2*i+ch] = s->before[2*old+ch] * (1-gain) + game[2*i+ch] * gain;
    }
    if (got) { s->last[0] = game[2*(got-1)]; s->last[1] = game[2*(got-1)+1]; }
    memset(game + got * 2, 0, (frames - got) * 2 * sizeof *game);
    if (got < frames) { s->playing = 0; s->fade = 0; s->splice = 0; }
}

// Same bounded, fail-closed timing windows as usb-audio-probe/measure_speed.
static inline enum usb_audio_speed usb_audio_measured_speed(unsigned interval, uint64_t us, unsigned packets)
{
    if (interval < 1 || interval > 4 || packets < 16)
        return USB_AUDIO_UNKNOWN;
    double average = (double)us / packets;
    unsigned hs = 125u << (interval - 1);
    int high = average >= hs * 0.6 && average <= hs + 225u;
    int full = average >= 600.0 && average <= 1400.0;
    return high == full ? USB_AUDIO_UNKNOWN : high ? USB_AUDIO_HIGH : USB_AUDIO_FULL;
}

// Resolve ambiguous interval-4 timing (~1000 us/packet) when the format's
// geometry is supported only at High Speed (never Full Speed).
static inline enum usb_audio_speed usb_audio_resolve_speed(const struct uac_format *f,
                                                           uint64_t us, unsigned packets)
{
    if (!f) return USB_AUDIO_UNKNOWN;
    enum usb_audio_speed s = usb_audio_measured_speed(f->interval, us, packets);
    if (s != USB_AUDIO_UNKNOWN) return s;
    if (f->interval == 4 && packets >= 16) {
        double average = (double)us / packets;
        struct usb_audio_geometry g;
        if (average >= 600.0 && average <= 1225.0 &&
            usb_audio_geometry(f, USB_AUDIO_HIGH, &g) &&
            !usb_audio_geometry(f, USB_AUDIO_FULL, &g))
            return USB_AUDIO_HIGH;
    }
    return USB_AUDIO_UNKNOWN;
}

// Confirm measured speed across two consecutive pipelined transfers so a
// userspace collection stall on the first cannot misclassify HS as FS.
static inline enum usb_audio_speed usb_audio_confirm_speed(const struct uac_format *f,
                                                           uint64_t first_us, uint64_t second_us,
                                                           unsigned packets)
{
    enum usb_audio_speed a = usb_audio_resolve_speed(f, first_us, packets);
    enum usb_audio_speed b = usb_audio_resolve_speed(f, second_us, packets);
    return a != USB_AUDIO_UNKNOWN && a == b ? a : USB_AUDIO_UNKNOWN;
}

enum usb_audio_mode { USB_AUDIO_AUTOMATIC, USB_AUDIO_ALWAYS, USB_AUDIO_MANUAL, USB_AUDIO_OFF };

// Saved identity is preferred among eligible devices in every enabled mode.
static inline int usb_audio_preferred(int mode, int saved_vid, int saved_pid, int vid, int pid)
{
    return mode >= USB_AUDIO_AUTOMATIC && mode <= USB_AUDIO_MANUAL &&
           (saved_vid || saved_pid) && saved_vid == vid && saved_pid == pid;
}

struct usb_audio_candidate { int vid, pid, available; };
// Returns count when none can open. Availability includes policy, lease and retry state.
static inline size_t usb_audio_pick(int mode, int saved_vid, int saved_pid,
                                   const struct usb_audio_candidate *devices, size_t count)
{
    size_t picked = count;
    if (mode < USB_AUDIO_AUTOMATIC || mode >= USB_AUDIO_OFF) return count;
    for (size_t i = 0; i < count; i++) {
        int saved = usb_audio_preferred(mode, saved_vid, saved_pid, devices[i].vid, devices[i].pid);
        if (!devices[i].available || (mode == USB_AUDIO_MANUAL && !saved)) continue;
        if (saved) return i;
        if (picked == count) picked = i;
    }
    return picked;
}

struct usb_audio_choices { int out_vid, out_pid, in_vid, in_pid; };
// Saved directional USB IDs only apply while that direction is set to USB audio (4).
static inline struct usb_audio_choices usb_audio_active_choices(int speaker, int microphone,
    int out_vid, int out_pid, int in_vid, int in_pid)
{
    struct usb_audio_choices c = {0, 0, 0, 0};
    if (speaker == 4) { c.out_vid = out_vid; c.out_pid = out_pid; }
    if (microphone == 4) { c.in_vid = in_vid; c.in_pid = in_pid; }
    return c;
}
static inline int usb_audio_can_open_stream(size_t active_streams)
{
    return active_streams < USB_AUDIO_MAX_STREAMS;
}
// First 4 busy retries wait 1 s; later retries back off exponentially up to 30 s
// instead of permanently suppressing a node temporarily held by another opener.
static inline uint64_t usb_audio_busy_backoff_ms(unsigned tries)
{
    if (tries < 5) return 1000u;
    unsigned shift = tries - 5;
    if (shift > 4) shift = 4;
    uint64_t ms = (uint64_t)5000u << shift;
    return ms > 30000u ? 30000u : ms;
}
static inline int usb_audio_matches(int vid, int pid, int other_vid, int other_pid)
{
    return (vid || pid) && vid == other_vid && pid == other_pid;
}
static inline int usb_audio_manual_match(int vid, int pid, int saved_vid, int saved_pid,
                                        const struct usb_audio_choices *c)
{
    return usb_audio_matches(vid, pid, saved_vid, saved_pid) ||
           usb_audio_matches(vid, pid, c->out_vid, c->out_pid) ||
           usb_audio_matches(vid, pid, c->in_vid, c->in_pid);
}
struct usb_audio_selection_candidate { int vid, pid, available, play, record; };
static inline void usb_audio_select(int mode, int saved_vid, int saved_pid,
    const struct usb_audio_choices *c, const struct usb_audio_selection_candidate *devices,
    size_t count, size_t picked[2])
{
    picked[0] = picked[1] = count;
    if (mode < USB_AUDIO_AUTOMATIC || mode >= USB_AUDIO_OFF) return;
    for (unsigned input = 0; input < 2; input++) {
        int vid = input ? c->in_vid : c->out_vid, pid = input ? c->in_pid : c->out_pid;
        int explicit_choice = vid || pid;
        // An unspecified direction shares the explicit peer when possible.
        int peer_vid = input ? c->out_vid : c->in_vid, peer_pid = input ? c->out_pid : c->in_pid;
        int prefer_vid = explicit_choice ? vid : peer_vid || peer_pid ? peer_vid : saved_vid;
        int prefer_pid = explicit_choice ? pid : peer_vid || peer_pid ? peer_pid : saved_pid;
        for (size_t i = 0; i < count; i++) {
            int match = usb_audio_matches(prefer_vid, prefer_pid, devices[i].vid, devices[i].pid);
            if (!devices[i].available || !(input ? devices[i].record : devices[i].play) ||
                ((explicit_choice || mode == USB_AUDIO_MANUAL) && !match)) continue;
            if (picked[input] == count || match) picked[input] = i;
            if (match) break;
        }
    }
    // No directional choices: preserve the existing one-device automatic path.
    if (!(c->out_vid || c->out_pid || c->in_vid || c->in_pid)) {
        size_t one = count;
        for (size_t i = 0; i < count; i++) {
            int match = usb_audio_matches(saved_vid, saved_pid, devices[i].vid, devices[i].pid);
            if (!devices[i].available || (mode == USB_AUDIO_MANUAL && !match)) continue;
            if (one == count || match) one = i;
            if (match) break;
        }
        picked[0] = one < count && devices[one].play ? one : count;
        picked[1] = one < count && devices[one].record ? one : count;
    }
}

static inline int usb_audio_retry_available(unsigned failures, uint64_t retry_at, uint64_t now)
{
    return failures < 3 && now >= retry_at;
}

static inline int usb_audio_retry(unsigned *failures)
{
    return ++*failures < 3;
}

// Signed UAC volume units: 1/256 dB. Round down to an advertised step.
static inline int usb_audio_volume_value(int step, int min, int max, int resolution)
{
    int ceiling = max < 0 ? max : 0;
    int value = ceiling - (10 - (step < 0 ? 0 : step > 10 ? 10 : step)) * 4 * 256;
    if (value < min) value = min;
    if (resolution > 0) value = min + (value - min) / resolution * resolution;
    return value;
}

static inline int usb_audio_is_sony(uint16_t vid)
{
    return vid == 0x054c;
}

static inline int usb_audio_is_dualsense(uint16_t vid, uint16_t pid)
{
    return usb_audio_is_sony(vid) && (pid == 0x0ce6 || pid == 0x0df2);
}

static inline int usb_audio_inventory_visible(uint16_t vid, uint16_t pid)
{
    (void)pid;
    return !usb_audio_is_sony(vid);
}

enum usb_audio_lease_action { USB_AUDIO_LEAVE, USB_AUDIO_TAKE, USB_AUDIO_RELEASE };
// EIO alone is not proof of removal: a taken device still needs handback.
static inline int usb_audio_device_gone(int error)
{
    return error == ENXIO || error == ENODEV || error == ENOENT;
}
static inline int usb_audio_needs_handback(int taken, int gone)
{
    return taken && !gone;
}
// Directional picker IDs are deliberately absent: only Settings revoke this grant.
static inline int usb_audio_same_manual_policy(int mode, int vid, int pid,
                                              int opened_mode, int opened_vid, int opened_pid)
{
    return mode == USB_AUDIO_MANUAL && mode == opened_mode && vid == opened_vid && pid == opened_pid;
}
// A taken device stays idle between picker selections until the call/policy ends.
static inline int usb_audio_keep_open(int selected, int taken, int in_call,
                                      enum usb_audio_lease_action action)
{
    return action != USB_AUDIO_RELEASE && (selected || (taken && in_call));
}
// kernel_state is the ownership observed before opening, retained during a lease.
// TAKE permits an open/detach; LEAVE preserves the kernel-free always-open path.
static inline enum usb_audio_lease_action usb_audio_lease_action(int mode, int matches_saved,
    int kernel_state, int in_call, int handback_failed, int is_dualsense)
{
    if (is_dualsense || handback_failed || mode < USB_AUDIO_AUTOMATIC || mode >= USB_AUDIO_OFF ||
        (mode == USB_AUDIO_MANUAL && !matches_saved) || kernel_state < 0)
        return USB_AUDIO_RELEASE;
    if (!kernel_state) return USB_AUDIO_LEAVE;
    return in_call && (mode == USB_AUDIO_ALWAYS || mode == USB_AUDIO_MANUAL)
        ? USB_AUDIO_TAKE : USB_AUDIO_RELEASE;
}

static inline const char *usb_audio_format_reason(const struct uac_format *f, int output)
{
    struct usb_audio_geometry g;
    if (!f->present) return "no 48 kHz mono/stereo PCM";
    if (output && f->sync_type == 1 && f->feedback_endpoint)
        return "asynchronous output with feedback not supported yet";
    if (!usb_audio_geometry(f, USB_AUDIO_FULL, &g) && !usb_audio_geometry(f, USB_AUDIO_HIGH, &g))
        return "unsupported packet geometry";
    return "";
}

static inline int usb_audio_can_play(const struct uac_device *d)
{
    return !*usb_audio_format_reason(&d->playback, 1);
}
static inline int usb_audio_can_record(const struct uac_device *d)
{
    return !*usb_audio_format_reason(&d->capture, 0);
}

// Hardware support is independent of kernel ownership and the saved policy.
static inline const char *usb_audio_reason(const struct uac_device *d)
{
    int play = usb_audio_can_play(d), record = usb_audio_can_record(d);
    if (!play && !record)
        return d->playback.present ? usb_audio_format_reason(&d->playback, 1)
                                  : usb_audio_format_reason(&d->capture, 0);
    if (play && record && d->capture.interface_index == d->playback.interface_index)
        return "shared playback/capture streaming interface unsupported";
    return "";
}

// kernel: 0 = audio interfaces rejected, 1 = attached, -1 = uncertain.
static inline const char *usb_audio_policy_reason(int mode, uint16_t saved_vid, uint16_t saved_pid,
                                                  uint16_t vid, uint16_t pid,
                                                  const struct uac_device *d, int kernel)
{
    if (usb_audio_is_sony(vid)) return "Handled by the console";
    if (kernel < 0) return "Cannot check PS5 ownership";
    const char *reason = usb_audio_reason(d);
    if (*reason) return reason;
    if (mode == USB_AUDIO_OFF) return "USB headset is Off";
    if (mode == USB_AUDIO_MANUAL && (vid != saved_vid || pid != saved_pid))
        return "Not the selected USB device";
    if (mode < USB_AUDIO_AUTOMATIC || mode > USB_AUDIO_OFF) return "Invalid USB headset mode";
    if (kernel > 0 && mode == USB_AUDIO_AUTOMATIC) return "PS5 is using it";
    return "";
}

// Only the selected, supported audio functions: AC parents first, then AS indices.
// Never use bInterfaceNumber for FreeBSD ioctls or include incidental HID/MIDI.
static inline unsigned usb_audio_detach_list(const struct uac_device *d, uint8_t indices[256])
{
    const struct uac_format *formats[] = {&d->playback, &d->capture};
    uint8_t selected[256] = {0};
    unsigned count = 0;
    for (unsigned n = 0; n < 2; n++) {
        const struct uac_format *f = formats[n];
        if (!(n ? usb_audio_can_record(d) : usb_audio_can_play(d))) continue;
        if (d->interface_kind[f->control_index] == 1) selected[f->control_index] = 1;
        if (d->interface_kind[f->interface_index] == 2) selected[f->interface_index] = 1;
    }
    for (unsigned kind = 1; kind <= 2; kind++)
        for (unsigned i = 0; i < d->interface_count; i++)
            if (selected[i] && d->interface_kind[i] == kind) indices[count++] = (uint8_t)i;
    return count;
}

static inline void usb_audio_encode(uint8_t *out, const float *stereo, size_t frames,
                                    const struct uac_format *f, uint32_t *random)
{
    for (size_t i = 0; i < frames; i++)
        for (unsigned ch = 0; ch < f->channels; ch++) {
            double v = f->channels == 1 ? ((double)stereo[2*i] + stereo[2*i+1]) * 0.5 : stereo[2*i+ch];
            if (!isfinite(v)) v = 0;
            if (v > 1) v = 1;
            if (v < -1) v = -1;
            int64_t scale = (int64_t)1 << (f->bits - 1);
            double quantized = v * (double)scale;
            if (f->subslot == 2) {
                // Two independent uniforms: TPDF in (-1, 1) int16 LSBs.
                *random = *random * 1664525u + 1013904223u;
                double a = (double)(*random >> 8) / 16777216.0;
                *random = *random * 1664525u + 1013904223u;
                quantized += a - (double)(*random >> 8) / 16777216.0;
            }
            int64_t sample = llround(quantized);
            if (sample >= scale) sample = scale - 1;
            if (sample < -scale) sample = -scale;
            uint32_t word = (uint32_t)sample << (f->subslot * 8 - f->bits);
            for (unsigned b = 0; b < f->subslot; b++)
                *out++ = (uint8_t)(word >> (b * 8));
        }
}

static inline size_t usb_audio_decode(int16_t *mono, const uint8_t *in, size_t bytes,
                                      const struct uac_format *f)
{
    size_t frames = bytes / (f->channels * f->subslot);
    for (size_t i = 0; i < frames; i++) {
        int32_t sum = 0;
        for (unsigned ch = 0; ch < f->channels; ch++, in += f->subslot) {
            // UAC PCM valid bits are left justified in the subslot, as in the probe.
            uint32_t word = uac_le(in, f->subslot) >> (f->subslot * 8 - 16);
            sum += word >= 32768 ? (int32_t)word - 65536 : (int32_t)word;
        }
        mono[i] = (int16_t)(sum / f->channels);
    }
    return frames;
}
