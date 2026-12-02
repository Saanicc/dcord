// SPDX-License-Identifier: AGPL-3.0-or-later
#include "../src/bt/profile.h"
#include <assert.h>
#include <stdio.h>

int main(void)
{
    assert(!bt_profile_reset_after_disconnect(1));
    assert(bt_profile_reset_after_disconnect(0));
    for (int out = 0; out < 2; out++)
        for (int in = 0; in < 2; in++)
            for (int airpods = 0; airpods < 2; airpods++)
                for (int handsfree = 0; handsfree < 2; handsfree++)
                    for (int failed = 0; failed < 2; failed++)
                        for (int call = 0; call < 2; call++) {
                            struct bt_profile p = bt_profile_decide(out, in, airpods, handsfree, failed, call);
                            // Today's Automatic behavior: coupled ownership, mic only during calls.
                            if (out == in) {
                                int old_call = out && call;
                                int old_sco = old_call && (!airpods || failed || handsfree);
                                assert(p.sco == old_sco);
                                assert(p.aacp == (airpods && old_call && !old_sco));
                                assert(p.call_playback == old_call);
                            }
                            assert(p.a2dp == !p.sco);
                            assert(p.call_playback == (out && call));
                            if (!in || !call) assert(!p.sco && !p.aacp);
                            if (in && call) {
                                assert(p.sco != p.aacp);
                                assert(p.aacp == (airpods && !handsfree && !failed));
                            }
                        }
    puts("Bluetooth profile: all 64 directional/profile/call combinations passed");
    return 0;
}
