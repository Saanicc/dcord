// SPDX-License-Identifier: AGPL-3.0-or-later
// Pure transport policy. Ownership is directional; only a call's mic needs SCO/AACP.
#pragma once

struct bt_profile { int a2dp, sco, aacp, call_playback; };

static inline struct bt_profile bt_profile_decide(int out_is_bt, int in_is_bt, int airpods,
                                                 int bt_handsfree, int aacp_failed, int in_call)
{
    const int mic = in_is_bt && in_call;
    const int sco = mic && (!airpods || bt_handsfree || aacp_failed);
    struct bt_profile p = {!sco, sco, mic && !sco, out_is_bt && in_call};
    return p;
}

// disconnect() can preserve a confirmed incoming reconnection and its channels.
static inline int bt_profile_reset_after_disconnect(int link_up)
{
    return !link_up;
}
