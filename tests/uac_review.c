// SPDX-License-Identifier: AGPL-3.0-or-later
#include <assert.h>
#include <stdlib.h>
#include "../src/uac_desc.h"

#define IFACE(n, alt, eps, sub, proto) 9, 4, n, alt, eps, 1, sub, proto, 0

static void duplicate_headers(void)
{
    // Keep the short terminal at the allocation boundary: HEADER state must not
    // turn a four-byte entity into a validated UAC2 terminal.
    const uint8_t descriptors[] = {
        9, 2, 83, 0, 2, 1, 0, 0x80, 50,
        IFACE(1, 0, 0, 2, 0x20), IFACE(1, 1, 1, 2, 0x20),
        16, 0x24, 1, 1, 0, 1, 1, 0, 0, 0, 2, 0, 0, 0, 0, 0,
        6, 0x24, 2, 1, 2, 16, 7, 5, 1, 0x0d, 192, 0, 1,
        IFACE(0, 0, 0, 1, 0x20),
        9, 0x24, 1, 0, 1, 0, 0, 1, 1,
        5, 0x24, 1, 0, 2,
        4, 0x24, 2, 1
    };
    assert(sizeof descriptors == 83);
    uint8_t *data = malloc(sizeof descriptors);
    assert(data);
    memcpy(data, descriptors, sizeof descriptors);
    struct uac_device dev;
    assert(uac_parse(data, sizeof descriptors, &dev) == 1);
    assert(!dev.playback.present);
    free(data);

    // Repeated, otherwise valid UAC1 headers also fail closed.
    uint8_t repeated[] = {
        9, 2, 0, 0, 2, 1, 0, 0x80, 50,
        IFACE(0, 0, 0, 1, 0),
        9, 0x24, 1, 0, 1, 0, 0, 1, 1,
        9, 0x24, 1, 0, 1, 0, 0, 1, 1,
        IFACE(1, 0, 0, 2, 0), IFACE(1, 1, 1, 2, 0),
        7, 0x24, 1, 1, 1, 1, 0,
        11, 0x24, 2, 1, 2, 2, 16, 1, 0x80, 0xbb, 0,
        7, 5, 1, 9, 192, 0, 1
    };
    repeated[2] = sizeof repeated;
    assert(uac_parse(repeated, sizeof repeated, &dev) == 1);
    assert(!dev.playback.present);
    repeated[22] = 2; // UAC2 followed by UAC1 must not inherit a UAC2 match.
    assert(uac_parse(repeated, sizeof repeated, &dev) == 1);
    assert(!dev.playback.present);
}

static void clock_dag(void)
{
    uint8_t data[256] = {9, 2, 0, 0, 1, 1, 0, 0x80, 50,
                          IFACE(0, 0, 0, 1, 0x20)};
    size_t size = 18;
    // Small shared DAG, with repeated pins and no clock source.
    for (unsigned id = 1; id <= 6; id++) {
        uint8_t selector[] = {13, 0x24, 0x0b, id, 6,
                              id + 1, id + 1, id + 1, id + 1, id + 1, id + 1, 3, 0};
        memcpy(data + size, selector, sizeof selector);
        size += sizeof selector;
    }
    data[2] = (uint8_t)size;
    struct uac_device dev;
    assert(uac_parse(data, size, &dev) == 0); // Validate before internal walks.
    struct uac_format f = {0};
    assert(!uac_clock(data, size, 0, 1, &f, 0));
    struct uac_clock_walk walk;
    uac_clock_init(data, size, 0, &walk);
    memset(&f, 0, sizeof f);
    assert(!uac_clock_walk(data, size, 0, 1, &f, 0, &walk));
    assert(walk.visits == 7);

    // First route reaches entity 7 too deep; a shorter pin must revisit it.
    data[18 + 6] = 7;
    uint8_t selector[] = {8, 0x24, 0x0b, 7, 1, 8, 3, 0};
    memcpy(data + size, selector, sizeof selector);
    size += sizeof selector;
    uint8_t source[] = {8, 0x24, 0x0a, 8, 3, 7, 0, 0};
    memcpy(data + size, source, sizeof source);
    size += sizeof source;
    data[2] = (uint8_t)size;
    assert(uac_parse(data, size, &dev) == 0);
    memset(&f, 0, sizeof f);
    // Start at depth 1 so the long route exhausts the eight-entity limit.
    assert(uac_clock(data, size, 0, 1, &f, 1));
    assert(f.clock_source == 8 && f.selector_pin[0] == 2);
    uac_clock_init(data, size, 0, &walk);
    walk.visits = UAC_CLOCK_VISITS;
    memset(&f, 0, sizeof f);
    assert(!uac_clock_walk(data, size, 0, 8, &f, 0, &walk));
    assert(!f.clock_source && walk.visits == UAC_CLOCK_VISITS);
    walk.visits--;
    assert(uac_clock_walk(data, size, 0, 8, &f, 0, &walk));
    assert(f.clock_source == 8 && walk.visits == UAC_CLOCK_VISITS);

}

static int accept_clock_11(const struct uac_format *f, void *ctx)
{
    unsigned *calls = (unsigned *)ctx;
    (*calls)++;
    return f->clock_source == 11;
}

static int reject_all_clocks(const struct uac_format *f, void *ctx)
{
    (void)f;
    (*(unsigned *)ctx)++;
    return 0;
}

static void playback_feature_bypass(void)
{
    // UAC1 topology with IT 1 (USB playback), IT 7 (mic), FU 2 (qualifying),
    // FU 5 (no volume), Mixer 6 (2 pins), OT 3 (headphones -> FU 2), OT 4 (aux).
    uint8_t desc[] = {
        9, 2, 0, 0, 2, 1, 0, 0x80, 50,
        IFACE(0, 0, 0, 1, 0),
        9, 0x24, 1, 0, 1, 0, 0, 1, 1,
        12, 0x24, 2, 1, 1, 1, 0, 2, 3, 0, 0, 0,
        12, 0x24, 2, 7, 1, 2, 0, 1, 0, 0, 0, 0,
        10, 0x24, 6, 2, 1, 1, 3, 0, 0, 0,
        10, 0x24, 6, 5, 1, 1, 0, 0, 0, 0,
        12, 0x24, 4, 6, 2, 7, 7, 2, 3, 0, 0, 0,
        9, 0x24, 3, 3, 2, 3, 0, 2, 0,
        9, 0x24, 3, 4, 1, 3, 0, 7, 0,
        IFACE(1, 0, 0, 2, 0), IFACE(1, 1, 1, 2, 0),
        7, 0x24, 1, 1, 1, 1, 0,
        11, 0x24, 2, 1, 2, 2, 16, 1, 0x80, 0xbb, 0,
        9, 5, 2, 9, 192, 0, 1, 0, 0,
    };
    desc[2] = (uint8_t)(sizeof desc & 0xffu);
    desc[3] = (uint8_t)(sizeof desc >> 8);
    // Find Mixer 6 pin 2 offset and OT 4 bSourceID offset.
    size_t mixer_pin2 = 0, ot4_src = 0;
    for (size_t off = 9; off < sizeof desc; off += desc[off]) {
        if (desc[off + 1] == 0x24 && desc[off + 2] == 4 && desc[off + 3] == 6)
            mixer_pin2 = off + 6;
        if (desc[off + 1] == 0x24 && desc[off + 2] == 3 && desc[off + 3] == 4)
            ot4_src = off + 7;
    }
    assert(mixer_pin2 && ot4_src);

    struct uac_device dev;
    assert(uac_parse(desc, sizeof desc, &dev) == 1 && dev.playback.present);
    // Unrelated OT 4 sourced from mic IT 7: hardware gain on FU 2 is valid.
    struct uac_feature f = uac_playback_feature(desc, sizeof desc, &dev.playback);
    assert(f.id == 2 && f.volume_mask == 1 && f.mute == 1);

    // Direct bypass: OT 4 -> IT 1 without FU must disable hardware gain.
    desc[ot4_src] = 1;
    assert(uac_playback_feature(desc, sizeof desc, &dev.playback).id == 0);

    // Non-qualifying FU bypass: OT 4 -> FU 5 (no volume) -> IT 1 must disable hardware gain.
    desc[ot4_src] = 5;
    assert(uac_playback_feature(desc, sizeof desc, &dev.playback).id == 0);

    // Mixer unrelated to playback (OT 4 -> Mixer 6 -> IT 7 only): still valid.
    desc[ot4_src] = 6;
    desc[mixer_pin2] = 7;
    f = uac_playback_feature(desc, sizeof desc, &dev.playback);
    assert(f.id == 2);

    // Mixer bypass (OT 4 -> Mixer 6 -> {IT 7, IT 1}): playback leaks past FU 2 -> reject.
    desc[mixer_pin2] = 1;
    assert(uac_playback_feature(desc, sizeof desc, &dev.playback).id == 0);
}

static void playback_feature_mixer(void)
{
    uint8_t desc[] = {
        9, 2, 0, 0, 2, 1, 0, 0x80, 50,
        IFACE(0, 0, 0, 1, 0),
        9, 0x24, 1, 0, 1, 0, 0, 1, 1,
        12, 0x24, 2, 1, 1, 1, 0, 2, 3, 0, 0, 0,
        12, 0x24, 2, 7, 1, 2, 0, 1, 0, 0, 0, 0,
        10, 0x24, 6, 2, 1, 1, 3, 0, 0, 0,
        9, 0x24, 6, 8, 7, 1, 3, 3, 0,
        13, 0x24, 4, 6, 2, 2, 8, 2, 3, 0, 0, 0, 0,
        10, 0x24, 6, 9, 6, 1, 3, 0, 0, 0,
        9, 0x24, 3, 3, 2, 3, 0, 9, 0,
        9, 0x24, 3, 4, 1, 3, 0, 8, 0,
        IFACE(1, 0, 0, 2, 0), IFACE(1, 1, 1, 2, 0),
        7, 0x24, 1, 1, 1, 1, 0,
        11, 0x24, 2, 1, 2, 2, 16, 1, 0x80, 0xbb, 0,
        9, 5, 2, 9, 192, 0, 1, 0, 0,
    };
    desc[2] = (uint8_t)(sizeof desc & 0xffu);
    desc[3] = (uint8_t)(sizeof desc >> 8);
    size_t mix = 0, fu = 0, capture = 0;
    for (size_t off = 9; off < sizeof desc; off += desc[off]) {
        if (desc[off + 1] != 0x24) continue;
        if (desc[off + 2] == 4 && desc[off + 3] == 6) mix = off;
        if (desc[off + 2] == 6 && desc[off + 3] == 2) fu = off;
        if (desc[off + 2] == 3 && desc[off + 3] == 4) capture = off;
    }
    assert(mix && fu && capture);
    struct uac_device dev;
    assert(uac_parse(desc, sizeof desc, &dev) == 1 && dev.playback.present);
    const char *reason;
    // Choose playback FU 2 upstream of mixer, never mic FU 8 or mixed/sidetone FU 9.
    struct uac_feature f = uac_playback_feature_reason(desc, sizeof desc, &dev.playback, &reason);
    assert(f.id == 2 && !strcmp(reason, "exclusive playback FU"));
    desc[mix + 2] = 5; // Selector: safe playback FU still upstream; do not select a pin.
    assert(uac_playback_feature(desc, sizeof desc, &dev.playback).id == 2);
    desc[mix + 6] = 1;
    assert(uac_playback_feature_reason(desc, sizeof desc, &dev.playback, &reason).id == 0);
    assert(!strcmp(reason, "ambiguous mixer/selector playback inputs"));
    desc[mix + 6] = 8;
    desc[mix + 2] = 4;
    desc[fu + 6] = 0; // Only mixed FU 9 has volume: unsafe for sidetone.
    assert(uac_playback_feature(desc, sizeof desc, &dev.playback).id == 0);
    desc[fu + 6] = 3;
    desc[capture + 4] = 1; desc[capture + 5] = 1;
    desc[capture + 7] = 2; // Playback FU shared with USB capture.
    assert(uac_playback_feature_reason(desc, sizeof desc, &dev.playback, &reason).id == 0);
    assert(!strcmp(reason, "FU shared with USB capture"));
}

static void clock_select_fallback(void)
{
    uint8_t desc[] = {
        9, 2, 0, 0, 2, 1, 0, 0x80, 50,
        IFACE(0, 0, 0, 1, 0x20),
        9, 0x24, 1, 0, 2, 1, 0, 0, 0,
        8, 0x24, 0x0a, 10, 3, 7, 0, 0,
        8, 0x24, 0x0a, 11, 3, 7, 0, 0,
        9, 0x24, 0x0b, 20, 2, 10, 11, 3, 0,
        17, 0x24, 2, 1, 1, 1, 0, 20, 2, 3, 0, 0, 0, 0, 0, 0, 0,
        IFACE(1, 0, 0, 2, 0x20), IFACE(1, 1, 1, 2, 0x20),
        16, 0x24, 1, 1, 0, 1, 1, 0, 0, 0, 2, 0, 0, 0, 0, 0,
        6, 0x24, 2, 1, 2, 16,
        7, 5, 1, 0x0d, 192, 0, 1,
    };
    desc[2] = (uint8_t)(sizeof desc & 0xffu);
    desc[3] = (uint8_t)(sizeof desc >> 8);
    struct uac_device dev;
    assert(uac_parse(desc, sizeof desc, &dev) == 1 && dev.playback.present);
    assert(dev.playback.clock_source == 10 && dev.playback.selectors == 1 &&
           dev.playback.selector_id[0] == 20 && dev.playback.selector_pin[0] == 1);

    unsigned calls = 0;
    assert(uac_clock_select(desc, sizeof desc, &dev.playback, accept_clock_11, &calls));
    assert(calls == 2 && dev.playback.clock_source == 11 && dev.playback.selector_pin[0] == 2);

    calls = 0;
    assert(!uac_clock_select(desc, sizeof desc, &dev.playback, reject_all_clocks, &calls));
    assert(calls == 2 && dev.playback.clock_source == 11 && dev.playback.selector_pin[0] == 2);
}

int main(void)
{
    duplicate_headers();
    clock_dag();
    playback_feature_bypass();
    playback_feature_mixer();
    clock_select_fallback();
    return 0;
}
