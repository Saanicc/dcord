// SPDX-License-Identifier: AGPL-3.0-or-later
#ifndef UAC_DESC_H
#define UAC_DESC_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define UAC_NONE 255u
#define UAC_CLOCK_DEPTH 8u
#define UAC_CLOCK_VISITS 256u

struct uac_format {
    uint8_t present, interface_number, interface_index, alt_setting, alt_index;
    uint8_t control_interface, control_index, endpoint, interval, sync_type;
    uint8_t feedback_endpoint, channels, subslot, bits, terminal;
    uint8_t clock_source, clock_selector, selectors, multipliers;
    uint8_t selector_id[UAC_CLOCK_DEPTH], selector_pin[UAC_CLOCK_DEPTH];
    uint8_t multiplier_id[UAC_CLOCK_DEPTH];
    uint8_t frequency_control, fixed_48000, clock_controls;
    uint16_t version, max_packet_size, packet_capacity;
};

struct uac_device {
    struct uac_format playback, capture;
    uint8_t control_interface, control_index;
    uint16_t version, interface_count;
    // Indexed by FreeBSD interface index. Only AC (1) and AS (2) are marked.
    uint8_t interface_kind[256], interface_number[256], zero_alt[256];
};

static inline uint16_t uac_le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (uint16_t)p[1] << 8);
}

static inline uint32_t uac_le(const uint8_t *p, unsigned n)
{
    uint32_t value = 0;
    for (unsigned i = 0; i < n; i++)
        value |= (uint32_t)p[i] << (8 * i);
    return value;
}

// All internal walks run only after the complete descriptor chain is validated.
static inline const uint8_t *uac_entity(const uint8_t *data, size_t size,
                                      uint8_t control, uint8_t id)
{
    int active = 0;
    for (size_t off = data[0]; off < size; off += data[off]) {
        const uint8_t *d = data + off;
        if (d[1] == 4)
            active = d[2] == control && d[3] == 0 && d[5] == 1 && d[6] == 1;
        else if (active && d[1] == 0x24 && d[0] >= 4 && d[2] != 1 && d[3] == id)
            return d;
    }
    return NULL;
}

struct uac_feature {
    uint8_t id, volume_mask, mute; // mask bit 0: master; bits 1/2: L/R
};

static inline int uac_reaches_terminal(const uint8_t *data, size_t size,
                                       uint8_t control, uint16_t version,
                                       uint8_t start_id, uint8_t target)
{
    if (!start_id || !target) return 0;
    if (start_id == target) return 1;
    uint8_t seen[256] = {0}, queue[256];
    unsigned head = 0, tail = 0;
    seen[start_id] = 1;
    queue[tail++] = start_id;
    while (head < tail) {
        uint8_t id = queue[head++];
        const uint8_t *d = uac_entity(data, size, control, id);
        if (!d || d[0] < 5) continue;
        const uint8_t *sources = NULL;
        unsigned count = 0;
        if (d[2] == 6 || (version == 0x200 && d[2] == 0x0d)) {
            sources = d + 4;
            count = 1;
        } else if ((d[2] == 4 || d[2] == 5) && d[0] >= 5u + d[4]) {
            sources = d + 5;
            count = d[4];
        } else if (version == 0x200 && d[2] == 7 && d[0] >= 7) {
            sources = d + 6;
            count = 1;
        } else if (((version < 0x200 && (d[2] == 7 || d[2] == 8)) ||
                    (version == 0x200 && (d[2] == 8 || d[2] == 9))) &&
                   d[0] >= 7 && d[0] >= 7u + d[6]) {
            sources = d + 7;
            count = d[6];
        }
        for (unsigned i = 0; i < count; i++) {
            uint8_t next = sources[i];
            if (!next) continue;
            if (next == target) return 1;
            if (!seen[next]) {
                seen[next] = 1;
                queue[tail++] = next;
            }
        }
    }
    return 0;
}

static inline struct uac_feature uac_playback_feature_reason(const uint8_t *data, size_t size,
                                                            const struct uac_format *f, const char **reason)
{
    const struct uac_feature empty = {0, 0, 0};
    struct uac_feature result = empty;
    *reason = "no playback terminal or unsupported channels";
    if (!data || size < 9 || !f->present || f->channels < 1 || f->channels > 2) return result;
    const uint8_t *input = uac_entity(data, size, f->control_interface, f->terminal);
    if (!input || input[0] < 6 || input[2] != 2 || uac_le16(input + 4) != 0x0101) return result;
    *reason = "no physical output path to playback terminal";
    for (size_t off = data[0]; off < size; off += data[off]) {
        const uint8_t *terminal = data + off;
        if (terminal[1] != 0x24 || terminal[0] < (f->version == 0x200 ? 12 : 9) ||
            terminal[2] != 3 || uac_le16(terminal + 4) == 0x0101 ||
            uac_entity(data, size, f->control_interface, terminal[3]) != terminal) continue;
        if (!uac_reaches_terminal(data, size, f->control_interface, f->version, terminal[7], f->terminal)) continue;
        *reason = "cyclic or incomplete playback path";
        uint8_t id = terminal[7], seen[256] = {0};
        struct uac_feature found = empty;
        while (id && !seen[id] && id != f->terminal) {
            seen[id] = 1;
            const uint8_t *d = uac_entity(data, size, f->control_interface, id);
            if (!d || d[0] < 7) { *reason = "missing or short entity on playback path"; break; }
            if (d[2] == 4 || d[2] == 5) {
                if (!d[4] || d[0] < 5u + d[4]) { *reason = "malformed mixer/selector"; break; }
                uint8_t source = 0;
                unsigned paths = 0;
                for (unsigned pin = 0; pin < d[4]; pin++) {
                    if (!uac_reaches_terminal(data, size, f->control_interface, f->version,
                                              d[5 + pin], f->terminal)) continue;
                    source = d[5 + pin];
                    paths++;
                }
                if (paths != 1) { *reason = "ambiguous mixer/selector playback inputs"; break; }
                // A downstream FU could also change microphone sidetone. Only
                // accept a FU upstream of the mixing/selection point.
                found = empty;
                id = source;
                continue;
            }
            if (d[2] != 6) { *reason = "unsupported entity on playback path"; break; }
            unsigned width = f->version == 0x200 ? 4 : d[5];
            unsigned start = f->version == 0x200 ? 5 : 6;
            if (!width || width > 4 || d[0] < start + width + 1 || (d[0] - start - 1) % width) {
                *reason = "malformed feature controls";
                break;
            }
            unsigned controls = (d[0] - start - 1) / width;
            unsigned mask = 0, mute = 0;
            for (unsigned ch = 0; ch < controls && ch <= f->channels; ch++) {
                uint32_t bits = uac_le(d + start + ch * width, width);
                int volume = f->version == 0x200 ? (bits & 12) == 12 : !!(bits & 2);
                if (volume) mask |= 1u << ch;
                if (!ch) mute = f->version == 0x200 ? (bits & 3) == 3 : bits & 1;
            }
            unsigned all = ((1u << (f->channels + 1)) - 1) & ~1u;
            if ((mask & 1) || (mask & all) == all) {
                found.id = id;
                found.volume_mask = mask & 1 ? 1 : (uint8_t)all;
                found.mute = (uint8_t)mute;
            }
            id = d[4];
        }
        // Every playback path from f->terminal must pass through the single qualifying FU.
        if (id == f->terminal) {
            if (!found.id || (result.id && result.id != found.id)) {
                *reason = "playback bypasses a common writable volume FU";
                return empty;
            }
            result = found;
        } else {
            return empty;
        }
    }
    if (result.id) {
        // Never change a FU shared with the USB capture path.
        for (size_t off = data[0]; off < size; off += data[off]) {
            const uint8_t *t = data + off;
            if (t[1] == 0x24 && t[0] >= (f->version == 0x200 ? 12 : 9) && t[2] == 3 &&
                uac_le16(t + 4) == 0x0101 && uac_entity(data, size, f->control_interface, t[3]) == t &&
                uac_reaches_terminal(data, size, f->control_interface, f->version, t[7], result.id)) {
                *reason = "FU shared with USB capture";
                return empty;
            }
        }
        *reason = "exclusive playback FU";
    }
    return result;
}

static inline struct uac_feature uac_playback_feature(const uint8_t *data, size_t size,
                                                     const struct uac_format *f)
{
    const char *reason;
    return uac_playback_feature_reason(data, size, f, &reason);
}

// Choose the first resolvable selector input. Runtime explicitly selects/verifies
// these pins. Cycles and excessive paths are rejected, never silently truncated.
struct uac_clock_walk {
    const uint8_t *entity[256];
    uint8_t depth[256];
    unsigned visits;
};

static inline void uac_clock_init(const uint8_t *data, size_t size, uint8_t control,
                                   struct uac_clock_walk *walk)
{
    memset(walk, 0, sizeof *walk);
    memset(walk->depth, UAC_CLOCK_DEPTH, sizeof walk->depth);
    int active = 0;
    // Index once instead of rescanning the full configuration for every graph edge.
    for (size_t off = data[0]; off < size; off += data[off]) {
        const uint8_t *d = data + off;
        if (d[1] == 4)
            active = d[2] == control && d[3] == 0 && d[5] == 1 && d[6] == 1;
        else if (active && d[1] == 0x24 && d[0] >= 4 && d[2] != 1 && !walk->entity[d[3]])
            walk->entity[d[3]] = d;
    }
}

static inline int uac_clock_walk_ex(const uint8_t *data, size_t size, uint8_t control,
                                    uint8_t id, struct uac_format *f, unsigned depth,
                                    struct uac_clock_walk *walk,
                                    int (*accept)(const struct uac_format *, void *),
                                    void *context)
{
    if (!id || depth >= UAC_CLOCK_DEPTH || (!accept && depth >= walk->depth[id]) ||
        walk->visits >= UAC_CLOCK_VISITS)
        return 0;
    // A shorter route may succeed where a previous route hit the depth limit.
    if (!accept)
        walk->depth[id] = (uint8_t)depth;
    walk->visits++;
    for (unsigned n = 0; n < f->selectors; n++)
        if (f->selector_id[n] == id)
            return 0;
    for (unsigned n = 0; n < f->multipliers; n++)
        if (f->multiplier_id[n] == id)
            return 0;
    const uint8_t *d = walk->entity[id];
    if (!d)
        return 0;
    if (d[2] == 0x0a && d[0] >= 8) {
        f->clock_source = id;
        f->clock_controls = d[5];
        return !accept || accept(f, context);
    }
    if (d[2] == 0x0b && d[0] >= 7 && d[4] && d[0] >= 7u + d[4] && f->selectors < UAC_CLOCK_DEPTH) {
        for (unsigned pin = 1; pin <= d[4]; pin++) {
            struct uac_format trial = *f;
            unsigned n = trial.selectors++;
            trial.selector_id[n] = id;
            trial.selector_pin[n] = (uint8_t)pin;
            if (!trial.clock_selector)
                trial.clock_selector = id;
            if (uac_clock_walk_ex(data, size, control, d[4 + pin], &trial, depth + 1, walk,
                                  accept, context)) {
                *f = trial;
                return 1;
            }
        }
    } else if (d[2] == 0x0c && d[0] >= 7 && f->multipliers < UAC_CLOCK_DEPTH) {
        f->multiplier_id[f->multipliers++] = id;
        return uac_clock_walk_ex(data, size, control, d[4], f, depth + 1, walk, accept, context);
    }
    return 0;
}

static inline int uac_clock_walk(const uint8_t *data, size_t size, uint8_t control,
                                 uint8_t id, struct uac_format *f, unsigned depth,
                                 struct uac_clock_walk *walk)
{
    return uac_clock_walk_ex(data, size, control, id, f, depth, walk, NULL, NULL);
}

static inline int uac_clock(const uint8_t *data, size_t size, uint8_t control,
                            uint8_t id, struct uac_format *f, unsigned depth)
{
    struct uac_clock_walk walk;
    uac_clock_init(data, size, control, &walk);
    return uac_clock_walk(data, size, control, id, f, depth, &walk);
}

// Enumerate bounded clock paths through a runtime validator (accept), stopping at
// the first path that passes. Updates *f only on success.
static inline int uac_clock_select(const uint8_t *data, size_t size, struct uac_format *f,
                                   int (*accept)(const struct uac_format *, void *),
                                   void *context)
{
    if (!data || !f || !f->present || size < 9 || data[0] != 9 || data[1] != 2 ||
        uac_le16(data + 2) != size)
        return 0;
    const uint8_t *t = uac_entity(data, size, f->control_interface, f->terminal);
    if (!t || !((t[2] == 2 && t[0] >= 17) || (t[2] == 3 && t[0] >= 12)))
        return 0;
    struct uac_format trial = *f;
    trial.clock_source = 0;
    trial.clock_selector = 0;
    trial.selectors = 0;
    trial.multipliers = 0;
    trial.clock_controls = 0;
    struct uac_clock_walk walk;
    uac_clock_init(data, size, f->control_interface, &walk);
    if (!uac_clock_walk_ex(data, size, f->control_interface, t[t[2] == 2 ? 7 : 8],
                           &trial, 0, &walk, accept, context))
        return 0;
    *f = trial;
    return 1;
}

static inline int uac_owner(const uint8_t *data, size_t size,
                            const struct uac_device *dev, struct uac_format *f)
{
    int iad_first = -1, iad_count = 0, owner = -1;
    for (size_t off = data[0]; off < size; off += data[off]) {
        const uint8_t *d = data + off;
        if (d[1] == 11 && d[4] == 1 && f->interface_number >= d[2] &&
            (unsigned)f->interface_number < (unsigned)d[2] + d[3]) {
            iad_first = d[2];
            iad_count = d[3];
        }
    }
    for (unsigned i = 0; i < dev->interface_count; i++) {
        if (dev->interface_kind[i] != 1)
            continue;
        int active = 0, matches = 0, headers = 0;
        uint16_t version = 0;
        uint8_t number = dev->interface_number[i];
        for (size_t off = data[0]; off < size; off += data[off]) {
            const uint8_t *d = data + off;
            if (d[1] == 4)
                active = d[2] == number && d[3] == 0;
            else if (active && d[1] == 0x24 && d[0] >= 5 && d[2] == 1) {
                if (headers++) {
                    matches = 0;
                    break; // One collection header per AudioControl interface.
                }
                version = uac_le16(d + 3);
                if (version >= 0x100 && version < 0x200 && d[0] >= 8 && d[0] >= 8u + d[7])
                    for (unsigned n = 0; n < d[7]; n++)
                        matches |= d[8 + n] == f->interface_number;
                else if (version == 0x200 && d[0] >= 9) {
                    const uint8_t *t = uac_entity(data, size, number, f->terminal);
                    matches = t && ((t[2] == 2 && t[0] >= 17) || (t[2] == 3 && t[0] >= 12));
                    if (iad_first >= 0)
                        matches &= number >= iad_first && number < iad_first + iad_count;
                }
            }
        }
        if (!matches || (version >= 0x200) != (f->version >= 0x200))
            continue;
        if (owner >= 0)
            return 0; // Ambiguous entity IDs across unassociated collections.
        owner = (int)i;
        f->control_interface = number;
        f->control_index = (uint8_t)i;
        f->version = version;
    }
    if (owner < 0)
        return 0;
    if (f->version == 0x200) {
        const uint8_t *t = uac_entity(data, size, f->control_interface, f->terminal);
        return t && ((t[2] == 2 && t[0] >= 17) || (t[2] == 3 && t[0] >= 12)) &&
               uac_clock(data, size, f->control_interface,
                              t[t[2] == 2 ? 7 : 8], f, 0);
    }
    return 1;
}

static inline unsigned uac_score(const struct uac_format *f, int input)
{
    if (input)
        return (f->bits == 16 && f->subslot == 2 ? 100u : 0u) +
               (f->channels == 1 ? 10u : 0u);
    return (f->channels == 2 ? 1024u : 0u) + f->bits * 8u + (4u - f->subslot);
}

static inline void uac_pick(const uint8_t *data, size_t size,
                            struct uac_device *dev, struct uac_format *f, int pcm,
                            int (*usable)(const struct uac_format *, void *), void *context)
{
    if (!pcm || !f->alt_setting || !f->endpoint || !f->interval ||
        !f->packet_capacity || f->channels < 1 || f->channels > 2 ||
        f->subslot < 2 || f->subslot > 4 || f->bits < 16 ||
        f->bits > f->subslot * 8 || dev->zero_alt[f->interface_index] == UAC_NONE ||
        !uac_owner(data, size, dev, f))
        return;
    int input = !!(f->endpoint & 0x80);
    if (usable && !usable(f, context))
        return;
    struct uac_format *best = input ? &dev->capture : &dev->playback;
    f->present = 1;
    if (!best->present || uac_score(f, input) > uac_score(best, input))
        *best = *f;
}

// Return -1 for malformed/truncated input, 0 for no AudioStreaming interface,
// 1 for an audio device (possibly with no supported PCM alternate setting).
// UAC1 rates are checked here; UAC2 clock GET_RANGE is mandatory at runtime.
static inline int uac_parse_filtered(const uint8_t *data, size_t size, struct uac_device *out,
                                     int (*usable)(const struct uac_format *, void *), void *context)
{
    if (!data || !out || size < 9 || size > 65535 || data[0] != 9 ||
        data[1] != 2 || uac_le16(data + 2) != size)
        return -1;
    memset(out, 0, sizeof *out);
    memset(out->zero_alt, UAC_NONE, sizeof out->zero_alt);
    out->control_interface = out->control_index = UAC_NONE;
    uint8_t indices[256], alt_count[256] = {0}, kinds[256] = {0};
    memset(indices, UAC_NONE, sizeof indices);
    int has_streaming = 0;
    // Validate first: no later traversal may read a partial descriptor.
    for (size_t off = 9; off < size;) {
        if (size - off < 2)
            return -1;
        const uint8_t *d = data + off;
        size_t n = d[0];
        if (n < 2 || n > size - off || (d[1] == 4 && n < 9) ||
            (d[1] == 5 && n < 7) || (d[1] == 11 && n < 8) ||
            ((d[1] == 0x24 || d[1] == 0x25) && n < 3))
            return -1;
        if (d[1] == 4) {
            uint8_t number = d[2];
            if (indices[number] == UAC_NONE) {
                if (out->interface_count >= 255)
                    return -1;
                indices[number] = (uint8_t)out->interface_count++;
            }
            unsigned index = indices[number];
            uint8_t kind = d[5] == 1 && (d[6] == 1 || d[6] == 2) ? d[6] : 0;
            if (alt_count[number] && kinds[number] != kind)
                return -1;
            kinds[number] = kind;
            if (alt_count[number] == 255)
                return -1;
            if (d[3] == 0)
                out->zero_alt[index] = alt_count[number];
            alt_count[number]++;
            out->interface_number[index] = number;
            if (d[5] == 1 && (d[6] == 1 || d[6] == 2)) {
                out->interface_kind[index] = d[6];
                has_streaming |= d[6] == 2;
            } else if (out->interface_kind[index])
                return -1; // Never mark an interface with a non-audio alternate.
        }
        off += n;
    }
    memset(alt_count, 0, sizeof alt_count);
    struct uac_format f;
    memset(&f, 0, sizeof f);
    int streaming = 0, pcm = 0, rate = 0, format = 0, last_data_ep = 0;
    for (size_t off = 9; off <= size;) {
        const uint8_t *d = data + off;
        if (off == size || d[1] == 4) {
            if (streaming)
                uac_pick(data, size, out, &f, pcm && rate && format, usable, context);
            if (off == size)
                break;
            memset(&f, 0, sizeof f);
            f.interface_number = d[2];
            f.interface_index = indices[d[2]];
            f.alt_setting = d[3];
            f.alt_index = alt_count[d[2]]++;
            f.version = d[7] == 0x20 ? 0x200 : 0x100;
            streaming = d[5] == 1 && d[6] == 2 && (d[7] == 0 || d[7] == 0x20);
            pcm = format = last_data_ep = 0;
            rate = f.version == 0x200;
        } else if (streaming && d[1] == 0x24) {
            if (d[2] == 1) {
                if (d[0] < (f.version == 0x200 ? 16 : 7))
                    return -1;
                f.terminal = d[3];
                pcm = f.version == 0x200 ? d[5] == 1 && (uac_le(d + 6, 4) & 1) :
                                          uac_le16(d + 5) == 1;
                if (f.version == 0x200)
                    f.channels = d[10];
            } else if (d[2] == 2) {
                if (d[0] < 4)
                    return -1;
                format = d[3] == 1;
                if (!format) {
                    off += d[0];
                    continue;
                }
                if (d[0] < (f.version == 0x200 ? 6 : 8))
                    return -1;
                if (f.version == 0x200) {
                    f.subslot = d[4];
                    f.bits = d[5];
                } else {
                    unsigned count = d[7];
                    if (d[0] < (count ? 8u + 3u * count : 14u))
                        return -1;
                    f.channels = d[4];
                    f.subslot = d[5];
                    f.bits = d[6];
                    rate = !count && uac_le(d + 8, 3) <= 48000 && uac_le(d + 11, 3) >= 48000;
                    for (unsigned n = 0; n < count; n++)
                        rate |= uac_le(d + 8 + 3 * n, 3) == 48000;
                    f.fixed_48000 = count == 1 && rate;
                }
            }
        } else if (streaming && d[1] == 5) {
            last_data_ep = 0;
            if ((d[3] & 3) == 1 && (d[3] & 0x30) == 0x10)
                f.feedback_endpoint = d[2];
            else if ((d[3] & 3) == 1 && (d[3] & 0x30) != 0x30 && (d[2] & 15)) {
                if (f.endpoint)
                    return -1; // More than one data endpoint in one AS alternate.
                f.endpoint = d[2];
                f.sync_type = (d[3] >> 2) & 3;
                f.max_packet_size = uac_le16(d + 4);
                unsigned transactions = 1 + ((f.max_packet_size >> 11) & 3);
                if (transactions == 4 || (f.max_packet_size & 0xe000) ||
                    (f.max_packet_size & 0x7ff) > 1024)
                    return -1;
                f.packet_capacity = (f.max_packet_size & 0x7ff) * transactions;
                f.interval = d[6];
                if (d[0] >= 9 && d[8])
                    f.feedback_endpoint = d[8];
                last_data_ep = 1;
            }
        } else if (streaming && last_data_ep && d[1] == 0x25 && d[2] == 1) {
            if (d[0] < 4)
                return -1;
            f.frequency_control = d[3] & 1;
        }
        off += d[0];
    }
    const struct uac_format *first = out->playback.present ? &out->playback : &out->capture;
    if (first->present) {
        out->control_interface = first->control_interface;
        out->control_index = first->control_index;
        out->version = first->version;
    }
    return has_streaming;
}

static inline int uac_parse(const uint8_t *data, size_t size, struct uac_device *out)
{
    return uac_parse_filtered(data, size, out, NULL, NULL);
}
#endif
