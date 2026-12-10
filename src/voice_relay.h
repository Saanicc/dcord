// SPDX-License-Identifier: AGPL-3.0-or-later
#ifndef VOICE_RELAY_H
#define VOICE_RELAY_H
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#define VOICE_RELAY_MAX 4096
#define VOICE_RELAY_VERSION 3
/* Shared by relay :9046 and framed app :9042 ("@", version byte, 64-byte key).
 * Relay uses the same hello; "#" + version + key declares non-console raw PCM.
 * Version 3 requires an OK admission reply before either peer opens audio.
 * C: flags bit 0 playback, bit 1 exclusive mic grant; LE32 revoke generation,
 * effective user and identity generation (12 bytes; version 2 used 4).
 * A: LE32 generation acknowledged after close or bounded close-failure retirement.
 * P/M: stereo playback / mono capture S16 PCM. S: relay port status.
 * T: relay -> core, three LE32 counters: underruns, primes, queued frames (5 s).
 * L: core -> framed app only, flags 0, LE16 min(1, selected-input raw RMS/6000) * 65535,
 * measured before gain/AGC, ~15 Hz while mic wanted and linked.
 * App expires L after 500 ms without capture, and clears on mute/link loss.
 * Unversioned producers are rejected; raw PCM producers must never open AudioIn.
 */
/* Incremental, bounded framing; unknown types still consume their whole payload. */
typedef struct {
    uint8_t header[4], payload[VOICE_RELAY_MAX];
    unsigned used, length;
} voice_relay_parser;
typedef int (*voice_relay_frame)(void *, uint8_t, uint8_t, const uint8_t *, unsigned);
static inline int voice_relay_feed(voice_relay_parser *p, const uint8_t *bytes, size_t n,
                                   voice_relay_frame frame, void *context)
{
    while (n) {
        unsigned target = p->used < 4 ? 4 : 4 + p->length;
        size_t take = target - p->used;
        if (take > n) take = n;
        if (p->used < 4) memcpy(p->header + p->used, bytes, take);
        else memcpy(p->payload + p->used - 4, bytes, take);
        p->used += (unsigned)take; bytes += take; n -= take;
        if (p->used == 4) {
            p->length = p->header[2] | (unsigned)p->header[3] << 8;
            if (p->length > VOICE_RELAY_MAX) { p->used = p->length = 0; return 0; } // never resume past the buffer
        }
        if (p->used == 4 + p->length) {
            const int ok = frame(context, p->header[0], p->header[1], p->payload, p->length);
            p->used = p->length = 0; // a rejected frame must not stall the next call
            if (!ok) return 0;
        }
    }
    return 1;
}
/* Drop only whole unsent playback frames. Preserve the remainder of a frame
 * already on the wire and all control frames, including close ACKs. */
static inline size_t voice_relay_prune_playback(uint8_t *tx, size_t length,
                                               const voice_relay_parser *sent)
{
    size_t keep = 0;
    if (sent->used) {
        uint8_t header[4]; memcpy(header, sent->header, 4);
        if (sent->used < 4) memcpy(header + sent->used, tx, 4 - sent->used);
        keep = 4 + (header[2] | (unsigned)header[3] << 8) - sent->used;
    }
    size_t at = keep, write = keep;
    while (at < length) {
        size_t n = 4 + (tx[at + 2] | (unsigned)tx[at + 3] << 8);
        if (tx[at] != 'P') { memmove(tx + write, tx + at, n); write += n; }
        at += n;
    }
    return write;
}
static inline void voice_relay_header(uint8_t *out, uint8_t type, uint8_t flags, unsigned len)
{
    out[0] = type; out[1] = flags; out[2] = (uint8_t)len; out[3] = (uint8_t)(len >> 8);
}
#endif
