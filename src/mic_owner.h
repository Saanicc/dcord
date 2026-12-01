// SPDX-License-Identifier: AGPL-3.0-or-later
#ifndef MIC_OWNER_H
#define MIC_OWNER_H
#include <stdint.h>

/* Relay is a persistent ShellUI service, not the transient visible panel.
 * A connected relay therefore owns console capture; app is the fallback.
 * Each changed command has a generation. Never grant the next producer until
 * the old producer acknowledges that generation after bounded AudioInClose attempts.
 * A socket remaining connected says nothing about a suspended producer.
 * There is deliberately no timeout grant: suspension can retain AudioIn and
 * elapsed time cannot prove closure. Such a handoff stays pending until resume
 * and close ACK (or transport retirement). The core itself never blocks.
 */
enum { MIC_NONE, MIC_APP, MIC_RELAY };
typedef struct {
    unsigned owner, target, waiting;
    uint32_t generation;
} mic_owner;
static inline unsigned mic_owner_pick(int wanted, int app, int relay)
{
    return !wanted ? MIC_NONE : relay ? MIC_RELAY : app ? MIC_APP : MIC_NONE;
}
/* Returns peer needing a revoke command, or zero. */
static inline unsigned mic_owner_select(mic_owner *m, unsigned target)
{
    m->target = target;
    if (m->waiting) return m->waiting;
    if (m->owner && m->owner != target) {
        m->waiting = m->owner;
        ++m->generation;
        return m->waiting;
    }
    m->owner = target;
    return MIC_NONE;
}
static inline void mic_owner_closed(mic_owner *m, unsigned peer, uint32_t generation)
{
    if (m->waiting == peer && m->generation == generation) {
        m->owner = MIC_NONE;
        m->waiting = MIC_NONE;
    }
}
/* Retire any unreachable peer, including core-side protocol/socket failures.
 * Playback backpressure must keep the socket open instead of retiring it. */
static inline void mic_owner_gone(mic_owner *m, unsigned peer)
{
    if (m->owner == peer) m->owner = MIC_NONE;
    if (m->waiting == peer) m->waiting = MIC_NONE;
}
static inline int mic_owner_granted(const mic_owner *m, unsigned peer)
{
    return m->owner == peer && !m->waiting;
}
/* Core commands use only bit 1 below bit 32. Local disconnect commands keep
 * bit 8 set at every serial value, including uint32_t wrap. */
static inline uint64_t mic_owner_local_command(uint32_t serial)
{
    return (uint64_t)serial << 32 | UINT64_C(256);
}
static inline int mic_owner_is_core_command(uint64_t command)
{
    return ((uint32_t)command & ~UINT32_C(2)) == 0;
}
static inline void mic_owner_pack(uint8_t out[4], uint32_t generation)
{
    for (unsigned i = 0; i < 4; ++i) out[i] = (uint8_t)(generation >> (8*i));
}
static inline uint32_t mic_owner_unpack(const uint8_t in[4])
{
    return (uint32_t)in[0] | (uint32_t)in[1]<<8 | (uint32_t)in[2]<<16 | (uint32_t)in[3]<<24;
}
#endif
