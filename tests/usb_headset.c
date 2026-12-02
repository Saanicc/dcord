// SPDX-License-Identifier: AGPL-3.0-or-later
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../src/usb_headset_audio.h"

static void lease_actions(void)
{
    // Unplug is terminal for both taken and kernel-free streams. EIO/ENOTTY
    // still require genuine handback, including its existing failure lockout.
    const int gone_errors[] = {ENXIO, ENODEV, ENOENT};
    for (unsigned i = 0; i < sizeof gone_errors / sizeof *gone_errors; i++) {
        assert(usb_audio_device_gone(gone_errors[i]));
        for (int taken = 0; taken <= 1; taken++)
            assert(!usb_audio_needs_handback(taken, usb_audio_device_gone(gone_errors[i])));
    }
    const int present_errors[] = {0, EIO, ENOTTY, EBUSY, EINTR};
    for (unsigned i = 0; i < sizeof present_errors / sizeof *present_errors; i++) {
        assert(!usb_audio_device_gone(present_errors[i]));
        assert(usb_audio_needs_handback(1, usb_audio_device_gone(present_errors[i])));
        assert(!usb_audio_needs_handback(0, usb_audio_device_gone(present_errors[i])));
    }
    // A fresh connection can be taken in the same call. A genuine failed
    // handback stays blocked across call leave/rejoin and picker choices.
    assert(usb_audio_lease_action(USB_AUDIO_ALWAYS, 1, 1, 1, 0, 0) == USB_AUDIO_TAKE);
    for (int call = 0; call <= 1; call++)
        for (int match = 0; match <= 1; match++)
            assert(usb_audio_lease_action(USB_AUDIO_ALWAYS, match, 1, call, 1, 0) == USB_AUDIO_RELEASE);
    // Manual take authorized by a direction survives changing that direction.
    assert(usb_audio_same_manual_policy(USB_AUDIO_MANUAL, 1, 2, USB_AUDIO_MANUAL, 1, 2));
    // Settings mode/device changes revoke the retained manual grant.
    assert(!usb_audio_same_manual_policy(USB_AUDIO_AUTOMATIC, 1, 2, USB_AUDIO_MANUAL, 1, 2));
    assert(!usb_audio_same_manual_policy(USB_AUDIO_MANUAL, 3, 2, USB_AUDIO_MANUAL, 1, 2));
    assert(!usb_audio_same_manual_policy(USB_AUDIO_MANUAL, 1, 3, USB_AUDIO_MANUAL, 1, 2));
    assert(usb_audio_keep_open(0, 1, 1, USB_AUDIO_TAKE));
    assert(!usb_audio_keep_open(0, 1, 0, USB_AUDIO_RELEASE));
    assert(!usb_audio_keep_open(0, 1, 1, USB_AUDIO_RELEASE));
    assert(!usb_audio_keep_open(0, 0, 1, USB_AUDIO_LEAVE));
    assert(usb_audio_keep_open(1, 0, 0, USB_AUDIO_LEAVE));
    // A lease selected for capture remains open after switching capture away.
    enum usb_audio_lease_action action = usb_audio_lease_action(USB_AUDIO_ALWAYS, 0, 1, 1, 0, 0);
    assert(usb_audio_keep_open(1, 1, 1, action));
    assert(usb_audio_keep_open(0, 1, 1, action));
    action = usb_audio_lease_action(USB_AUDIO_ALWAYS, 0, 1, 0, 0, 0);
    assert(!usb_audio_keep_open(0, 1, 0, action)); // Call ended.
    action = usb_audio_lease_action(USB_AUDIO_AUTOMATIC, 0, 1, 1, 0, 0);
    assert(!usb_audio_keep_open(1, 1, 1, action)); // Settings disqualifies even if selected.
    static const struct {
        int mode, match, kernel, call, failed, dualsense;
        enum usb_audio_lease_action action;
    } cases[] = {
        {0, 0, 1, 0, 0, 0, USB_AUDIO_RELEASE},
        {0, 1, 1, 1, 0, 0, USB_AUDIO_RELEASE},
        {0, 0, 0, 0, 0, 0, USB_AUDIO_LEAVE},
        {0, 1, 0, 1, 0, 0, USB_AUDIO_LEAVE},
        {1, 0, 1, 0, 0, 0, USB_AUDIO_RELEASE},
        {1, 0, 1, 1, 0, 0, USB_AUDIO_TAKE},
        {1, 1, 1, 1, 0, 0, USB_AUDIO_TAKE},
        {1, 0, 0, 0, 0, 0, USB_AUDIO_LEAVE},
        {1, 0, 0, 1, 0, 0, USB_AUDIO_LEAVE},
        {2, 0, 1, 1, 0, 0, USB_AUDIO_RELEASE},
        {2, 1, 1, 0, 0, 0, USB_AUDIO_RELEASE},
        {2, 1, 1, 1, 0, 0, USB_AUDIO_TAKE},
        {2, 1, 0, 0, 0, 0, USB_AUDIO_LEAVE},
        {2, 1, 0, 1, 0, 0, USB_AUDIO_LEAVE},
        {2, 0, 0, 1, 0, 0, USB_AUDIO_RELEASE},
        {3, 1, 0, 1, 0, 0, USB_AUDIO_RELEASE},
        {3, 1, 1, 1, 0, 0, USB_AUDIO_RELEASE},
        {1, 1, -1, 1, 0, 0, USB_AUDIO_RELEASE},
        {2, 1, -1, 1, 0, 0, USB_AUDIO_RELEASE},
        {1, 1, 1, 1, 1, 0, USB_AUDIO_RELEASE},
        {2, 1, 1, 1, 1, 0, USB_AUDIO_RELEASE},
        {1, 1, 0, 1, 1, 0, USB_AUDIO_RELEASE},
        {1, 1, 1, 1, 0, 1, USB_AUDIO_RELEASE},
        {2, 1, 0, 1, 0, 1, USB_AUDIO_RELEASE},
        {-1, 1, 1, 1, 0, 0, USB_AUDIO_RELEASE},
        {4, 1, 1, 1, 0, 0, USB_AUDIO_RELEASE},
    };
    for (unsigned i = 0; i < sizeof cases / sizeof *cases; i++) {
        assert(usb_audio_lease_action(cases[i].mode, cases[i].match, cases[i].kernel,
            cases[i].call, cases[i].failed, cases[i].dualsense) == cases[i].action);
    }
    for (int kernel = -1; kernel <= 1; kernel++) {
        struct uac_device d = {0};
        // DualSense (0ce6), DualSense Edge (0df2), and non-DualSense Sony audio (e.g. PULSE 3D 0cd3, 1234).
        const uint16_t ids[] = {0x0ce6, 0x0df2, 0x0cd3, 0x1234};
        for (unsigned i = 0; i < sizeof ids / sizeof *ids; i++) {
            assert(usb_audio_is_sony(0x054c));
            assert(!usb_audio_inventory_visible(0x054c, ids[i]));
            for (int mode = USB_AUDIO_AUTOMATIC; mode <= USB_AUDIO_OFF; mode++)
                assert(!strcmp(usb_audio_policy_reason(mode, 0x054c, ids[i],
                    0x054c, ids[i], &d, kernel), "Handled by the console"));
        }
    }
    assert(!usb_audio_is_sony(0x0b0e));
    assert(usb_audio_inventory_visible(0x0b0e, 0x0e37));
    assert(!usb_audio_inventory_visible(0x054c, 0x1234));
}

static void jabra_detach_list(void)
{
    // Jabra Evolve2 30 SE, UAC1: AC 0, capture 1, playback 2, HID 3.
    uint8_t bytes[] = {
        9, 2, 0, 0, 4, 1, 0, 0x80, 50,
        9, 4, 0, 0, 0, 1, 1, 0, 0,
        10, 0x24, 1, 0, 1, 10, 0, 2, 1, 2,
        9, 4, 1, 0, 0, 1, 2, 0, 0,
        9, 4, 1, 1, 1, 1, 2, 0, 0,
        7, 0x24, 1, 1, 1, 1, 0,
        20, 0x24, 2, 1, 1, 2, 16, 4,
        0x40, 0x1f, 0, 0x80, 0x3e, 0, 0x44, 0xac, 0, 0x80, 0xbb, 0,
        9, 5, 0x82, 0x05, 98, 0, 1, 0, 0,
        7, 0x25, 1, 1, 0, 0, 0,
        9, 4, 2, 0, 0, 1, 2, 0, 0,
        9, 4, 2, 1, 1, 1, 2, 0, 0,
        7, 0x24, 1, 2, 1, 1, 0,
        23, 0x24, 2, 1, 2, 2, 16, 5,
        0x40, 0x1f, 0, 0x80, 0x3e, 0, 0, 0x7d, 0, 0x44, 0xac, 0, 0x80, 0xbb, 0,
        9, 5, 0x02, 0x09, 196, 0, 1, 0, 0,
        7, 0x25, 1, 1, 0, 0, 0,
        9, 4, 3, 0, 1, 3, 0, 0, 0,
        7, 5, 0x81, 3, 16, 0, 10,
    };
    bytes[2] = sizeof bytes & 255;
    bytes[3] = sizeof bytes >> 8;
    struct uac_device d;
    assert(uac_parse(bytes, sizeof bytes, &d) == 1);
    assert(d.capture.present && d.capture.channels == 1 && d.capture.bits == 16);
    assert(d.capture.endpoint == 0x82 && d.capture.packet_capacity == 98);
    assert(d.playback.present && d.playback.channels == 2 && d.playback.bits == 16);
    assert(d.playback.endpoint == 0x02 && d.playback.packet_capacity == 196);
    uint8_t list[256];
    assert(usb_audio_detach_list(&d, list) == 3);
    assert(list[0] == 0); // AC always first; parent deduplicated.
    assert(list[1] == 1 && list[2] == 2);
    assert(d.interface_kind[3] == 0); // HID never selected.
    // Sparse bInterfaceNumbers must not leak into the ioctl indices.
    d.interface_number[0] = 4; d.interface_number[1] = 7; d.interface_number[2] = 9;
    d.capture.control_interface = d.playback.control_interface = 4;
    d.capture.interface_number = 7; d.playback.interface_number = 9;
    assert(usb_audio_detach_list(&d, list) == 3 && list[0] == 0 && list[1] < 3 && list[2] < 3);
    // An unsupported output must not detach its AS or any unrelated function.
    d.playback.present = 0;
    assert(usb_audio_detach_list(&d, list) == 2 && list[0] == 0 && list[1] == 1);
}

static void dither(void)
{
    struct uac_format f = {.channels = 2, .subslot = 2, .bits = 16};
    uint32_t random = 123;
    float stereo[2] = {0, 0};
    uint8_t bytes[8];
    long sum = 0;
    unsigned nonzero = 0;
    for (unsigned i = 0; i < 100000; i++) {
        usb_audio_encode(bytes, stereo, 1, &f, &random);
        for (unsigned ch = 0; ch < 2; ch++) {
            int sample = (int16_t)uac_le16(bytes + ch * 2);
            assert(sample >= -1 && sample <= 1);
            sum += sample;
            nonzero += sample != 0;
        }
    }
    assert(fabs((double)sum / 200000) < .01);
    assert(nonzero > 45000 && nonzero < 55000); // TPDF rounded noise: ~25% nonzero
    stereo[0] = 2; stereo[1] = -2;
    for (unsigned i = 0; i < 1000; i++) {
        usb_audio_encode(bytes, stereo, 1, &f, &random);
        assert(uac_le16(bytes) == 32767);
        assert((int16_t)uac_le16(bytes + 2) <= -32767);
    }
    for (unsigned subslot = 3; subslot <= 4; subslot++) {
        for (unsigned bits = 16; bits <= subslot * 8; bits++) {
            f.subslot = subslot; f.bits = bits;
            stereo[0] = stereo[1] = 0;
            uint32_t before = random;
            usb_audio_encode(bytes, stereo, 1, &f, &random);
            assert(random == before);
            for (unsigned n = 0; n < 2 * subslot; n++) assert(bytes[n] == 0);
        }
    }
}

static void priming(void)
{
    struct usb_audio_game_state s = {0};
    float game[USB_AUDIO_FRAMES * 2];
    assert(!usb_audio_game_begin(&s, USB_AUDIO_PRIME_FRAMES - 1, 0));
    for (unsigned i = 0; i < USB_AUDIO_FRAMES * 2; i++) game[i] = 1;
    usb_audio_game_end(&s, game, USB_AUDIO_FRAMES, 0);
    for (unsigned i = 0; i < USB_AUDIO_FRAMES * 2; i++) assert(game[i] == 0);
    assert(usb_audio_game_begin(&s, USB_AUDIO_PRIME_FRAMES, 0));
    for (unsigned i = 0; i < USB_AUDIO_FRAMES * 2; i++) game[i] = 1;
    usb_audio_game_end(&s, game, USB_AUDIO_FRAMES, USB_AUDIO_FRAMES);
    for (unsigned i = 0; i < USB_AUDIO_FADE_FRAMES; i++) {
        assert(fabsf(game[2*i] - (float)(i+1) / USB_AUDIO_FADE_FRAMES) < .00001f);
        assert(game[2*i] == game[2*i+1]);
    }
    assert(game[USB_AUDIO_FRAMES * 2 - 1] == 1);
    assert(usb_audio_game_begin(&s, 12, 0)); // steady playback needs no new threshold
    usb_audio_game_end(&s, game, USB_AUDIO_FRAMES, 12);
    assert(!s.playing && !s.fade);
    for (unsigned i = 24; i < USB_AUDIO_FRAMES * 2; i++) assert(game[i] == 0);
    assert(!usb_audio_game_begin(&s, USB_AUDIO_PRIME_FRAMES - 1, 0));
    assert(usb_audio_game_begin(&s, USB_AUDIO_PRIME_FRAMES, 0));
    assert(!usb_audio_game_begin(&s, 100, 1)); // descriptor queue drop/capture reopen
    assert(usb_audio_game_begin(&s, USB_AUDIO_PRIME_FRAMES, 1));
    for (unsigned i = 0; i < USB_AUDIO_FRAMES * 2; i++) game[i] = 1;
    usb_audio_game_end(&s, game, USB_AUDIO_FRAMES, USB_AUDIO_FRAMES);
    assert(game[0] > 0 && game[0] < .005f && game[478] == 1);
}

static void directional_selection(void)
{
    struct usb_audio_selection_candidate devices[] = {
        {0x06cb, 0x1595, 1, 1, 1}, {0x0b0e, 0x0e37, 1, 1, 1}, {3, 4, 1, 1, 1}
    };
    static const struct {
        struct usb_audio_choices choices;
        size_t output, input;
    } cases[] = {
        {{0x06cb, 0x1595, 0x06cb, 0x1595}, 0, 0}, // One duplex device.
        {{0x06cb, 0x1595, 0x0b0e, 0x0e37}, 0, 1}, // DAC output, Jabra input.
        {{99, 99, 0x0b0e, 0x0e37}, 3, 1}, // Absent output never plays on another USB device.
        {{0x06cb, 0x1595, 99, 99}, 0, 3},
        {{0, 0, 0x0b0e, 0x0e37}, 1, 1},
        {{0x06cb, 0x1595, 0, 0}, 0, 0},
    };
    for (int mode = USB_AUDIO_AUTOMATIC; mode <= USB_AUDIO_MANUAL; mode++) {
        for (unsigned i = 0; i < sizeof cases / sizeof *cases; i++) {
            size_t picked[2];
            usb_audio_select(mode, 3, 4, &cases[i].choices, devices, 3, picked);
            assert(picked[0] == cases[i].output && picked[1] == cases[i].input);
        }
    }
    struct usb_audio_choices choices = {0x06cb, 0x1595, 0x0b0e, 0x0e37};
    assert(usb_audio_manual_match(0x0b0e, 0x0e37, 3, 4, &choices));
    assert(usb_audio_manual_match(0x06cb, 0x1595, 3, 4, &choices));
    assert(usb_audio_manual_match(3, 4, 3, 4, &choices));
    assert(!usb_audio_manual_match(5, 6, 3, 4, &choices));
    assert(USB_AUDIO_SETTLE_MS == 10000u);
    assert(!usb_audio_retry_available(0, USB_AUDIO_SETTLE_MS, 3000));
    assert(!usb_audio_retry_available(0, USB_AUDIO_SETTLE_MS, 9999));
    assert(usb_audio_retry_available(0, USB_AUDIO_SETTLE_MS, 10000));
    assert(!usb_audio_retry_available(3, USB_AUDIO_SETTLE_MS, 99999));
    unsigned failures = 0;
    for (unsigned attempt = 0; attempt < 3; attempt++) {
        size_t picked[2];
        usb_audio_select(USB_AUDIO_ALWAYS, 0, 0, &choices, devices, 3, picked);
        assert(picked[0] == 0 && picked[1] == 1);
        devices[1].available = usb_audio_retry(&failures);
    }
    for (unsigned tick = 0; tick < 100; tick++) {
        size_t picked[2];
        usb_audio_select(USB_AUDIO_ALWAYS, 0, 0, &choices, devices, 3, picked);
        assert(picked[0] == 0 && picked[1] == 3); // Never alternate onto another mic.
    }
    choices = (struct usb_audio_choices){0};
    size_t picked[2];
    usb_audio_select(USB_AUDIO_AUTOMATIC, 3, 4, &choices, devices, 3, picked);
    assert(picked[0] == 2 && picked[1] == 2); // Legacy automatic: one device.
    devices[2].record = 0;
    usb_audio_select(USB_AUDIO_AUTOMATIC, 3, 4, &choices, devices, 3, picked);
    assert(picked[0] == 2 && picked[1] == 3); // No second automatic mic.
    usb_audio_select(USB_AUDIO_OFF, 0, 0, &choices, devices, 3, picked);
    assert(picked[0] == 3 && picked[1] == 3);
}

static void latency_trim(void)
{
    struct usb_audio_game_state s = {.playing = 1, .fade = USB_AUDIO_FADE_FRAMES, .last = {1, -1}};
    for (unsigned i = 0; i < 12; i++) assert(!usb_audio_game_trim(&s, 7200, USB_AUDIO_FRAMES));
    assert(usb_audio_game_trim(&s, 7200, USB_AUDIO_FRAMES) == 4800);
    float game[USB_AUDIO_FRAMES * 2] = {0};
    usb_audio_game_end(&s, game, USB_AUDIO_FRAMES, USB_AUDIO_FRAMES);
    assert(game[0] > .99f && game[1] < -.99f);
    assert(game[2*(USB_AUDIO_FADE_FRAMES-1)] == 0 && !s.splice);
    for (unsigned i = 0; i < 100; i++) assert(!usb_audio_game_trim(&s, 3840, USB_AUDIO_FRAMES));
    assert(!usb_audio_game_trim(&s, 7200, USB_AUDIO_FRAMES));
    assert(!usb_audio_game_trim(&s, 2400, USB_AUDIO_FRAMES));
    assert(!s.high_frames); // Brief bursts never accumulate across normal queue depths.
}

static void trim_crossfade(void)
{
    struct usb_audio_game_state s = {.playing = 1, .fade = USB_AUDIO_FADE_FRAMES};
    for (unsigned i = 0; i < 12; i++) assert(!usb_audio_game_trim(&s, 7200, USB_AUDIO_FRAMES));
    assert(usb_audio_game_trim(&s, 7200, USB_AUDIO_FRAMES) == 4800);
    float old[USB_AUDIO_FRAMES * 2], game[USB_AUDIO_FRAMES * 2];
    for (unsigned i = 0; i < USB_AUDIO_FRAMES; i++) {
        old[2*i] = .8f * sinf((float)i * .03f);
        old[2*i+1] = .6f * cosf((float)i * .04f);
        game[2*i] = -old[2*i];
        game[2*i+1] = -old[2*i+1];
    }
    // ga_read2 can split records; save only the first 5 ms of discarded audio.
    usb_audio_game_trim_save(&s, old, 73);
    usb_audio_game_trim_save(&s, old + 146, USB_AUDIO_FRAMES - 73);
    usb_audio_game_trim_save(&s, game, USB_AUDIO_FRAMES); // Later discarded samples cannot overwrite it.
    assert(s.splice_saved == USB_AUDIO_FADE_FRAMES);
    // The fade must also survive output block boundaries and keep stereo separate.
    usb_audio_game_end(&s, game, 80, 80);
    assert(s.splice == USB_AUDIO_FADE_FRAMES - 80);
    usb_audio_game_end(&s, game + 160, USB_AUDIO_FRAMES - 80, USB_AUDIO_FRAMES - 80);
    assert(!s.splice);
    for (unsigned i = 0; i < USB_AUDIO_FRAMES; i++) {
        float gain = i < USB_AUDIO_FADE_FRAMES ? (float)(i+1) / USB_AUDIO_FADE_FRAMES : 1;
        for (unsigned ch = 0; ch < 2; ch++)
            assert(fabsf(game[2*i+ch] - old[2*i+ch] * (1 - 2*gain)) < .00001f);
    }
    // Underrun or a capture gap cancels the old splice; priming starts clean.
    for (unsigned i = 0; i < 13; i++) usb_audio_game_trim(&s, 7200, USB_AUDIO_FRAMES);
    assert(s.splice);
    usb_audio_game_end(&s, game, USB_AUDIO_FRAMES, 0);
    assert(!s.splice && !s.playing && !s.fade);
    assert(usb_audio_game_begin(&s, USB_AUDIO_PRIME_FRAMES, 0));
    for (unsigned i = 0; i < 13; i++) usb_audio_game_trim(&s, 7200, USB_AUDIO_FRAMES);
    assert(s.splice);
    assert(usb_audio_game_begin(&s, USB_AUDIO_PRIME_FRAMES, 1));
    assert(!s.splice && !s.fade);
}

static void hardware_volume(void)
{
    // Headphone Zone x ddHiFi DAC 06cb:1595, complete probe-r4 configuration.
    const uint8_t dac[] = {
        0x09, 0x02, 0xa6, 0x01, 0x04, 0x01, 0x04, 0xa0, 0x32, 0x08, 0x0b, 0x00, 0x03, 0x01, 0x00, 0x20,
        0x00, 0x09, 0x04, 0x00, 0x00, 0x00, 0x01, 0x01, 0x20, 0x00, 0x09, 0x24, 0x01, 0x00, 0x02, 0x04,
        0x73, 0x00, 0x00, 0x08, 0x24, 0x0a, 0x09, 0x03, 0x07, 0x00, 0x00, 0x11, 0x24, 0x02, 0x01, 0x01,
        0x01, 0x00, 0x09, 0x02, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x24, 0x06, 0x02,
        0x01, 0x03, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x04, 0x0c, 0x24,
        0x03, 0x03, 0x01, 0x03, 0x04, 0x02, 0x09, 0x00, 0x00, 0x00, 0x08, 0x24, 0x0a, 0x0a, 0x03, 0x07,
        0x00, 0x00, 0x0c, 0x24, 0x03, 0x06, 0x01, 0x01, 0x00, 0x05, 0x0a, 0x00, 0x00, 0x00, 0x0e, 0x24,
        0x06, 0x05, 0x04, 0x03, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x06, 0x11, 0x24, 0x02, 0x04,
        0x01, 0x02, 0x03, 0x0a, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x09, 0x04, 0x01,
        0x00, 0x00, 0x01, 0x02, 0x20, 0x00, 0x09, 0x04, 0x01, 0x01, 0x01, 0x01, 0x02, 0x20, 0x00, 0x10,
        0x24, 0x01, 0x01, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x02, 0x03, 0x00, 0x00, 0x00, 0x00, 0x06,
        0x24, 0x02, 0x01, 0x02, 0x10, 0x07, 0x05, 0x01, 0x0d, 0xc0, 0x00, 0x01, 0x08, 0x25, 0x01, 0x00,
        0x00, 0x02, 0x02, 0x00, 0x09, 0x04, 0x01, 0x02, 0x01, 0x01, 0x02, 0x20, 0x00, 0x10, 0x24, 0x01,
        0x01, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x02, 0x03, 0x00, 0x00, 0x00, 0x00, 0x06, 0x24, 0x02,
        0x01, 0x03, 0x18, 0x07, 0x05, 0x01, 0x0d, 0x20, 0x01, 0x01, 0x08, 0x25, 0x01, 0x00, 0x00, 0x02,
        0x02, 0x00, 0x09, 0x04, 0x01, 0x03, 0x01, 0x01, 0x02, 0x20, 0x00, 0x10, 0x24, 0x01, 0x01, 0x00,
        0x01, 0x01, 0x00, 0x00, 0x00, 0x02, 0x03, 0x00, 0x00, 0x00, 0x00, 0x06, 0x24, 0x02, 0x01, 0x04,
        0x20, 0x07, 0x05, 0x01, 0x0d, 0x80, 0x01, 0x01, 0x08, 0x25, 0x01, 0x00, 0x00, 0x02, 0x02, 0x00,
        0x09, 0x04, 0x02, 0x00, 0x00, 0x01, 0x02, 0x20, 0x00, 0x09, 0x04, 0x02, 0x01, 0x01, 0x01, 0x02,
        0x20, 0x00, 0x10, 0x24, 0x01, 0x06, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00,
        0x00, 0x00, 0x06, 0x24, 0x02, 0x01, 0x02, 0x10, 0x07, 0x05, 0x81, 0x0d, 0x18, 0x00, 0x01, 0x08,
        0x25, 0x01, 0x00, 0x00, 0x02, 0x02, 0x00, 0x09, 0x04, 0x02, 0x02, 0x01, 0x01, 0x02, 0x20, 0x00,
        0x10, 0x24, 0x01, 0x06, 0x05, 0x01, 0x01, 0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00,
        0x06, 0x24, 0x02, 0x01, 0x03, 0x18, 0x07, 0x05, 0x81, 0x0d, 0x24, 0x00, 0x01, 0x08, 0x25, 0x01,
        0x00, 0x00, 0x02, 0x02, 0x00, 0x08, 0x0b, 0x03, 0x01, 0x03, 0x00, 0x00, 0x00, 0x09, 0x04, 0x03,
        0x00, 0x01, 0x03, 0x00, 0x00, 0x00, 0x09, 0x21, 0x11, 0x01, 0x00, 0x01, 0x22, 0x3f, 0x00, 0x07,
        0x05, 0x83, 0x03, 0x40, 0x00, 0x07,
    };
    struct uac_device d;
    assert(uac_parse(dac, sizeof dac, &d) == 1);
    struct uac_feature f = uac_playback_feature(dac, sizeof dac, &d.playback);
    assert(f.id == 2 && f.volume_mask == 6 && f.mute); // Master mute, L/R volume.
    f = uac_playback_feature(dac, sizeof dac, &d.capture);
    assert(!f.id); // Never mistake the microphone's FU 5 for playback gain.
    // Jabra UAC1 AC path: USB input terminal 1 -> FU 2 -> headphones terminal 3.
    uint8_t jabra[] = {
        9, 2, 0, 0, 2, 1, 0, 0x80, 50,
        9, 4, 0, 0, 0, 1, 1, 0, 0,
        9, 0x24, 1, 0, 1, 0, 0, 1, 1,
        12, 0x24, 2, 1, 1, 1, 0, 2, 3, 0, 0, 0,
        10, 0x24, 6, 2, 1, 1, 3, 0, 0, 0,
        9, 0x24, 3, 3, 2, 3, 0, 2, 0,
        9, 4, 1, 0, 0, 1, 2, 0, 0,
        9, 4, 1, 1, 1, 1, 2, 0, 0,
        7, 0x24, 1, 1, 1, 1, 0,
        11, 0x24, 2, 1, 2, 2, 16, 1, 0x80, 0xbb, 0,
        9, 5, 2, 9, 196, 0, 1, 0, 0,
    };
    jabra[2] = sizeof jabra; jabra[3] = sizeof jabra >> 8;
    assert(uac_parse(jabra, sizeof jabra, &d) == 1);
    f = uac_playback_feature(jabra, sizeof jabra, &d.playback);
    assert(f.id == 2 && f.volume_mask == 1 && f.mute);
    jabra[43] = 2; // FU sources itself: reject a cycle.
    assert(!uac_playback_feature(jabra, sizeof jabra, &d.playback).id);
    assert(usb_audio_volume_value(10, -96*256, 6*256, 256) == 0);
    assert(usb_audio_volume_value(5, -96*256, 0, 256) == -20*256);
    assert(usb_audio_volume_value(1, -96*256, 0, 256) == -36*256);
    assert(usb_audio_volume_value(0, -32*256, 0, 256) == -32*256);
    assert(usb_audio_volume_value(10, -96*256, -6*256, 256) == -6*256);
    assert(usb_audio_volume_value(5, -25*256, 0, 2*256) == -21*256);
}

static void wave3_helpers(void)
{
    // R2-3: saved directional USB IDs only apply when speaker/microphone == 4.
    struct usb_audio_choices c = usb_audio_active_choices(0, 0, 0x1111, 1, 0x2222, 2);
    assert(!c.out_vid && !c.out_pid && !c.in_vid && !c.in_pid);
    c = usb_audio_active_choices(4, 1, 0x1111, 1, 0x2222, 2);
    assert(c.out_vid == 0x1111 && c.out_pid == 1 && !c.in_vid && !c.in_pid);
    c = usb_audio_active_choices(3, 4, 0x1111, 1, 0x2222, 2);
    assert(!c.out_vid && !c.out_pid && c.in_vid == 0x2222 && c.in_pid == 2);
    struct usb_audio_selection_candidate devs[] = {
        {0x3333, 3, 1, 1, 1},
    };
    size_t picked[2];
    // Stale absent out/in IDs with speaker=0, microphone=0 must NOT block Device 0.
    c = usb_audio_active_choices(0, 0, 0x9999, 9, 0x8888, 8);
    usb_audio_select(USB_AUDIO_AUTOMATIC, 0, 0, &c, devs, 1, picked);
    assert(picked[0] == 0 && picked[1] == 0);

    // R2-6: global stream cap.
    assert(USB_AUDIO_MAX_STREAMS >= 4u);
    for (size_t n = 0; n < USB_AUDIO_MAX_STREAMS; n++) assert(usb_audio_can_open_stream(n));
    assert(!usb_audio_can_open_stream(USB_AUDIO_MAX_STREAMS));
    assert(!usb_audio_can_open_stream(USB_AUDIO_MAX_STREAMS + 5));

    // R2-16: capture candidates must obey speed-specific geometry filtering.
    uint8_t cap_desc[] = {
        9, 2, 0, 0, 2, 1, 0, 0x80, 50,
        9, 4, 0, 0, 0, 1, 1, 0, 0,
        9, 0x24, 1, 0, 1, 0, 0, 1, 1,
        9, 4, 1, 0, 0, 1, 2, 0, 0,
        // Alt 1: mono S16, 24 B/packet (HS-only: FS needs 96 B).
        9, 4, 1, 1, 1, 1, 2, 0, 0,
        7, 0x24, 1, 4, 1, 1, 0,
        11, 0x24, 2, 1, 1, 2, 16, 1, 0x80, 0xbb, 0,
        9, 5, 0x81, 5, 24, 0, 1, 0, 0,
        // Alt 2: stereo S16, 192 B/packet (fits both FS and HS).
        9, 4, 1, 2, 1, 1, 2, 0, 0,
        7, 0x24, 1, 4, 1, 1, 0,
        11, 0x24, 2, 1, 2, 2, 16, 1, 0x80, 0xbb, 0,
        9, 5, 0x81, 5, 192, 0, 1, 0, 0,
    };
    cap_desc[2] = (uint8_t)(sizeof cap_desc & 0xffu);
    cap_desc[3] = (uint8_t)(sizeof cap_desc >> 8);
    struct uac_device parsed;
    assert(usb_audio_parse(cap_desc, sizeof cap_desc, &parsed, USB_AUDIO_HIGH) == 1);
    assert(parsed.capture.present && parsed.capture.alt_setting == 1 && parsed.capture.channels == 1);
    assert(usb_audio_parse(cap_desc, sizeof cap_desc, &parsed, USB_AUDIO_FULL) == 1);
    assert(parsed.capture.present && parsed.capture.alt_setting == 2 && parsed.capture.channels == 2 &&
           parsed.capture.packet_capacity == 192);

    // R2-17: resolve ambiguous interval-4 timing for HS-only geometry.
    struct uac_format iv4 = {.present = 1, .endpoint = 0x81, .interval = 4, .sync_type = 1,
        .channels = 1, .subslot = 2, .bits = 16, .max_packet_size = 96, .packet_capacity = 96};
    assert(usb_audio_measured_speed(4, 32000, 32) == USB_AUDIO_UNKNOWN);
    assert(usb_audio_resolve_speed(&iv4, 32000, 32) == USB_AUDIO_HIGH);
    assert(usb_audio_resolve_speed(&iv4, 256000, 32) == USB_AUDIO_UNKNOWN);

    // R2-23: confirm speed across two pipelined transfers; collection stall fails closed.
    struct uac_format iv1 = {.present = 1, .endpoint = 0x01, .interval = 1, .sync_type = 3,
        .channels = 2, .subslot = 2, .bits = 16, .max_packet_size = 192, .packet_capacity = 192};
    assert(usb_audio_confirm_speed(&iv1, 8000, 8000, 64) == USB_AUDIO_HIGH);
    assert(usb_audio_confirm_speed(&iv1, 64000, 64000, 64) == USB_AUDIO_FULL);
    // 35 ms userspace collection stall on HS transfer 0 makes transfer 0 look like FS (43 ms)
    // while already-completed transfer 1 collects immediately (~50 us): must NOT misclassify as FS.
    assert(usb_audio_confirm_speed(&iv1, 43000, 50, 64) == USB_AUDIO_UNKNOWN);
    assert(usb_audio_confirm_speed(&iv1, 8000, 43000, 64) == USB_AUDIO_UNKNOWN);
    assert(usb_audio_confirm_speed(&iv4, 64000, 64000, 64) == USB_AUDIO_HIGH);

    // R2-24: stale age limit constant.
    assert(USB_AUDIO_STALE_MS > 0u && USB_AUDIO_STALE_MS <= 100u);

    // R2-25: busy discovery probes back off instead of stopping permanently after 5 tries.
    assert(usb_audio_busy_backoff_ms(1) == 1000u);
    assert(usb_audio_busy_backoff_ms(4) == 1000u);
    assert(usb_audio_busy_backoff_ms(5) == 5000u);
    assert(usb_audio_busy_backoff_ms(6) == 10000u);
    assert(usb_audio_busy_backoff_ms(7) == 20000u);
    assert(usb_audio_busy_backoff_ms(8) == 30000u);
    assert(usb_audio_busy_backoff_ms(50) == 30000u);
}

int main(void)
{
    wave3_helpers();
    directional_selection();
    latency_trim();
    trim_crossfade();
    hardware_volume();
    lease_actions();
    struct usb_audio_candidate devices[] = {{0x1111, 1, 1}, {0x1234, 0x5678, 1}, {0x2222, 2, 1}};
    for (int mode = USB_AUDIO_AUTOMATIC; mode <= USB_AUDIO_ALWAYS; mode++) {
        assert(usb_audio_pick(mode, 0x1234, 0x5678, devices, 3) == 1); // Saved beats first eligible.
        devices[1].available = 0; // Policy, retry delay or failed handback blocks saved device.
        assert(usb_audio_pick(mode, 0x1234, 0x5678, devices, 3) == 0);
        devices[0].available = 0;
        assert(usb_audio_pick(mode, 0x1234, 0x5678, devices, 3) == 2);
        devices[1].available = devices[0].available = 1;
        assert(usb_audio_pick(mode, 0, 0, devices, 3) == 0);
        assert(usb_audio_pick(mode, 0x9999, 9, devices, 3) == 0); // Unplugged saved device.
        assert(usb_audio_pick(mode, 0x2222, 2, devices, 3) == 2); // New pick switches slot.
    }
    assert(usb_audio_pick(USB_AUDIO_MANUAL, 0x1234, 0x5678, devices, 3) == 1);
    devices[1].available = 0;
    assert(usb_audio_pick(USB_AUDIO_MANUAL, 0x1234, 0x5678, devices, 3) == 3); // Manual never falls back.
    assert(usb_audio_pick(USB_AUDIO_OFF, 0x1234, 0x5678, devices, 3) == 3);
    jabra_detach_list();
    dither();
    priming();
    struct uac_format f = {.present = 1, .interval = 1, .sync_type = 3,
        .channels = 2, .subslot = 2, .bits = 16, .max_packet_size = 192, .packet_capacity = 192};
    struct usb_audio_geometry g;
    assert(usb_audio_geometry(&f, USB_AUDIO_HIGH, &g));
    assert(g.samples == 6 && g.packets == 64 && g.bytes == 24);
    assert(usb_audio_geometry(&f, USB_AUDIO_FULL, &g));
    assert(g.samples == 48 && g.packets == 8 && g.bytes == 192);
    assert(USB_AUDIO_TRANSFERS == 4);
    assert(g.samples * g.packets * USB_AUDIO_TRANSFERS == 1536); // FS: 32 ms coverage.
    assert(USB_AUDIO_PRIME_FRAMES == 2400 && USB_AUDIO_PRIME_FRAMES > 1536); // 50 ms, unchanged.
    for (unsigned interval = 1; interval <= 4; interval++) {
        f.interval = interval;
        assert(usb_audio_geometry(&f, USB_AUDIO_HIGH, &g));
        assert(g.samples * g.packets == USB_AUDIO_FRAMES);
        assert(g.samples * g.packets * USB_AUDIO_TRANSFERS == 1536); // HS: 32 ms at every supported interval.
        assert(g.packets == (64u >> (interval-1)));
        assert(g.packets <= USB_AUDIO_PACKETS && g.bytes <= USB_AUDIO_STRIDE);
    }
    assert(!usb_audio_geometry(&f, USB_AUDIO_FULL, &g));
    f.interval = 5;
    assert(!usb_audio_geometry(&f, USB_AUDIO_HIGH, &g));
    f.interval = 1; f.packet_capacity = 23;
    assert(!usb_audio_geometry(&f, USB_AUDIO_HIGH, &g));
    f.packet_capacity = 192; f.max_packet_size |= 0x800;
    assert(!usb_audio_geometry(&f, USB_AUDIO_FULL, &g));
    f.max_packet_size = 192;
    f.subslot = 4; f.bits = 32; f.packet_capacity = f.max_packet_size = 384;
    assert(usb_audio_geometry(&f, USB_AUDIO_FULL, &g) && g.bytes == 384 && g.packets == 8);
    assert(usb_audio_geometry(&f, USB_AUDIO_HIGH, &g) && g.bytes == 48 && g.packets == 64);
    f.subslot = 2; f.bits = 16; f.packet_capacity = f.max_packet_size = 192;

    assert(usb_audio_measured_speed(1, 4000, 32) == USB_AUDIO_HIGH);
    assert(usb_audio_measured_speed(1, 9000, 32) == USB_AUDIO_HIGH);
    assert(usb_audio_measured_speed(1, 32000, 32) == USB_AUDIO_FULL);
    assert(usb_audio_measured_speed(4, 32000, 32) == USB_AUDIO_UNKNOWN); // ambiguous
    assert(usb_audio_measured_speed(1, 16000, 32) == USB_AUDIO_UNKNOWN);
    assert(usb_audio_measured_speed(1, 500000, 32) == USB_AUDIO_UNKNOWN);

    struct uac_device d = {.playback = f};
    assert(!*usb_audio_reason(&d));
    assert(!*usb_audio_policy_reason(USB_AUDIO_ALWAYS, 0, 0, 0x0b0e, 0x0e37, &d, 0));
    assert(!strcmp(usb_audio_policy_reason(USB_AUDIO_ALWAYS, 0, 0, 0x054c, 0x1234, &d, 0),
                   "Handled by the console"));
    assert(!strcmp(usb_audio_policy_reason(USB_AUDIO_MANUAL, 0x054c, 0x0cd3, 0x054c, 0x0cd3, &d, 0),
                   "Handled by the console"));
    assert(!strcmp(usb_audio_policy_reason(USB_AUDIO_ALWAYS, 0, 0, 0x054c, 0x0ce6, &d, 0),
                   "Handled by the console"));

    d.playback.sync_type = 1; d.playback.feedback_endpoint = 0x83;
    assert(!strcmp(usb_audio_reason(&d), "asynchronous output with feedback not supported yet"));
    d.playback.feedback_endpoint = 0; // async without explicit feedback remains eligible
    assert(!*usb_audio_reason(&d));
    d.capture = f;
    assert(*usb_audio_reason(&d)); // same interface
    d.capture.interface_index = 2;
    assert(!*usb_audio_reason(&d));
    d.playback.present = 0;
    assert(!*usb_audio_reason(&d)); // capture-only
    assert(!usb_audio_can_play(&d) && usb_audio_can_record(&d));
    for (int mode = 0; mode < 4; mode++)
        for (int kernel = -1; kernel <= 1; kernel++)
            for (int match = 0; match < 2; match++)
                for (int play = 0; play < 2; play++)
                    for (int record = 0; record < 2; record++) {
                        d.playback = f; d.playback.interface_index = 1; d.playback.present = play;
                        d.capture = f; d.capture.interface_index = 2; d.capture.present = record;
                        const char *reason = usb_audio_policy_reason(mode, 0x06cb, match ? 0x1234 : 0xffff,
                                                                    0x06cb, 0x1234, &d, kernel);
                        int eligible = kernel >= 0 && (kernel == 0 || mode != USB_AUDIO_AUTOMATIC) &&
                                       mode != USB_AUDIO_OFF && (play || record) &&
                                       (mode != USB_AUDIO_MANUAL || match);
                        assert((!*reason) == eligible);
                        assert(usb_audio_can_play(&d) == play && usb_audio_can_record(&d) == record);
                    }
    // A bad output alternate must not hide a usable microphone.
    d.playback = f; d.playback.sync_type = 1; d.playback.feedback_endpoint = 0x83;
    d.capture = f; d.capture.interface_index = 2;
    assert(!usb_audio_can_play(&d) && usb_audio_can_record(&d));
    assert(!*usb_audio_reason(&d));
    assert(*usb_audio_policy_reason(USB_AUDIO_MANUAL, 0xffff, 0x1234, 0x06cb, 0x1234, &d, 0));

    const float stereo[] = {1, 1, -1, -1, .5f, .5f, -.5f, -.5f, .75f, -.75f, NAN, INFINITY};
    uint8_t bytes[6 * 2 * 4];
    int16_t mono[6];
    uint32_t random = 456;
    for (unsigned subslot = 2; subslot <= 4; subslot++) {
        for (unsigned bits = 16; bits <= subslot * 8; bits++) {
            f.subslot = subslot; f.bits = bits;
            for (unsigned channels = 1; channels <= 2; channels++) {
                f.channels = channels;
                memset(bytes, 0x55, sizeof bytes);
                usb_audio_encode(bytes, stereo, 6, &f, &random);
                assert(usb_audio_decode(mono, bytes, 6 * channels * subslot, &f) == 6);
                int tolerance = subslot == 2 ? 1 : 0;
                assert(mono[0] == 32767 && abs(mono[1] + 32768) <= tolerance);
                assert(abs(mono[2] - 16384) <= tolerance && abs(mono[3] + 16384) <= tolerance);
                assert(abs(mono[4]) <= tolerance && abs(mono[5]) <= tolerance);
                assert(bytes[subslot-1] == 0x7f); // little endian, left justified
                for (unsigned b = 0; b < (subslot * 8 - bits) / 8; b++) assert(bytes[b] == 0);
            }
        }
    }
    puts("PASS: USB headset 8ms FS/HS geometry/32ms coverage, TPDF bounds/mean/S16-only, priming/fade, directional selection/settle/exhaustion, FU layouts/volume mapping, latency trim/crossfade, PCM conversion");
}
