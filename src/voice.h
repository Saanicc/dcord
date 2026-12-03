// SPDX-License-Identifier: AGPL-3.0-or-later
// Discord voice connection: join/leave a server voice channel or a DM call, and stay
// present (muted by default). The state machine behind /api/voice (docs/voice-api.md).
#pragma once
#include <cJSON.h>
#include <stdint.h>

// Opcode 4 (VOICE_STATE_UPDATE) for the gateway thread to send. Empty channel = leave.
typedef struct {
    char guild[32];   // empty for DM calls
    char channel[32];
    int mute, deaf, system_mute;
    int leave_first; // Discord still lists us in a channel we have no connection to: leave, then join
} voice_op4;

void voice_set_self(const char *user_id);                      // READY
void voice_retry(void); // Retry now: ends the wait before the next resume
void voice_tick(void);  // the gateway thread, every second: a join that is never confirmed ends
void voice_init(const char *data_dir); // where our last gateway session id is kept
void voice_set_session_dir(const char *data_dir); // sets voice_session path without starting audio/mute workers
void voice_on_ready(cJSON *ready);      // READY: rejoin the wanted call or leave our own ghost
void voice_on_call(cJSON *d);           // CALL_CREATE: leave a ghost DM call from our previous run
void voice_join(const char *guild_id, const char *channel_id); // guild_id NULL for DM calls
void voice_leave(void);
// End the call now; the controller worker retains and releases console mute ownership.
// No console IPC or transaction-lock wait: safe before capture/controller teardown.
void voice_leave_deferred(void);
int voice_wait_stopped(int timeout_ms); // wait up to timeout_ms for active voice threads to exit
void voice_account_reset(void); // after leaving the previous account
void voice_mute_start(void); // once at initialization, independent of the gateway
void voice_mute_shutdown(void); // after capture/controller teardown; retries owned mute releases for up to
                                // ~10 s (12 s if a console call hangs), then returns even if one is still owned
void voice_console_unmuted(int32_t user); // controller lock held; cancel obsolete releases
// 1 while a call is wanted (joining, in it, or rejoining after a drop).
int voice_wanted(void);
// Nonzero call identity, stable across reconnects; zero after leaving.
unsigned voice_call_id(void);
// The connected call (for Go Live): guild ("" in a DM call), channel, our user id and the
// voice session id. 1 when connected.
int voice_current(char guild_id[32], char channel_id[32], char user_id[32], char session[64]);
// mute/deaf: 0 or 1, -1 keeps the current value. 0, or -1 when not in a call.
int voice_set_flags(int mute, int deaf);
// Audio engine: system mute changes never alter the user mute.
void voice_set_system_mute(int muted);
// Gateway thread, between reads: 1 with *out when op 4 must be sent now.
int voice_take_request(voice_op4 *out);
int voice_request_pending(void); // an op 4 waits for the gateway thread
// Gateway dispatch: VOICE_STATE_UPDATE and VOICE_SERVER_UPDATE. Other users are ignored.
void voice_on_state(cJSON *d);
void voice_on_server(cJSON *d);
// The reason the last voice command was refused ("" clears): shown as "refused" in GET /api/voice.
void voice_refuse(const char *why);
// GET /api/voice body; caller frees.
char *voice_state_json(void);
