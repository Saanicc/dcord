// SPDX-License-Identifier: AGPL-3.0-or-later
#include "../src/mic_owner.h"
#include <assert.h>
#include <stdio.h>

int main(void)
{
    assert(mic_owner_pick(0, 1, 1) == MIC_NONE);
    assert(mic_owner_pick(1, 0, 0) == MIC_NONE);
    assert(mic_owner_pick(1, 1, 0) == MIC_APP);
    assert(mic_owner_pick(1, 0, 1) == MIC_RELAY);
    assert(mic_owner_pick(1, 1, 1) == MIC_RELAY);
    mic_owner m = {0};
    assert(!mic_owner_select(&m, MIC_APP));
    assert(mic_owner_granted(&m, MIC_APP));
    assert(mic_owner_select(&m, MIC_RELAY) == MIC_APP);
    uint32_t serial = m.generation;
    assert(!mic_owner_granted(&m, MIC_APP) && !mic_owner_granted(&m, MIC_RELAY));
    // A suspended socket and arbitrarily many ticks cannot grant a second mic.
    for (unsigned i = 0; i < 10000; ++i) {
        assert(mic_owner_select(&m, MIC_RELAY) == MIC_APP);
        assert(m.generation == serial && !mic_owner_granted(&m, MIC_RELAY));
    }
    mic_owner_closed(&m, MIC_RELAY, serial); // Wrong producer.
    mic_owner_closed(&m, MIC_APP, serial - 1); // Stale close ACK.
    assert(m.waiting == MIC_APP);
    mic_owner_closed(&m, MIC_APP, serial);
    assert(!mic_owner_select(&m, MIC_RELAY));
    assert(mic_owner_granted(&m, MIC_RELAY));
    // Panel visibility/app reconnect do not evict the persistent relay service.
    assert(!mic_owner_select(&m, mic_owner_pick(1, 1, 1)));
    assert(mic_owner_granted(&m, MIC_RELAY));
    assert(mic_owner_select(&m, MIC_NONE) == MIC_RELAY);
    serial = m.generation;
    // Unmute before close ACK still must complete the in-flight revoke.
    assert(mic_owner_select(&m, MIC_RELAY) == MIC_RELAY);
    mic_owner_closed(&m, MIC_RELAY, serial);
    assert(!mic_owner_select(&m, MIC_RELAY));
    assert(mic_owner_granted(&m, MIC_RELAY));
    // Confirmed exit/EOF releases the barrier; mere socket presence never does.
    assert(mic_owner_select(&m, MIC_APP) == MIC_RELAY);
    mic_owner_gone(&m, MIC_RELAY);
    assert(!mic_owner_select(&m, MIC_APP) && mic_owner_granted(&m, MIC_APP));
    assert(!mic_owner_is_core_command(mic_owner_local_command(0)));
    assert(!mic_owner_is_core_command(mic_owner_local_command(0x00ffffff)));
    assert(!mic_owner_is_core_command(mic_owner_local_command(0x01000000)));
    assert(!mic_owner_is_core_command(mic_owner_local_command(UINT32_MAX)));
    assert(mic_owner_is_core_command(0) && mic_owner_is_core_command((uint64_t)UINT32_MAX << 32 | 2));
    uint8_t wire[4];
    mic_owner_pack(wire, 0xfedcba98);
    assert(mic_owner_unpack(wire) == 0xfedcba98);
    puts("mic owner: relay priority, exclusive close-ACK handoff, stale ACKs, suspension, mute and exit passed");
    return 0;
}
