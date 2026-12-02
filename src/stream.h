// SPDX-License-Identifier: AGPL-3.0-or-later
// Go Live: the Discord side of a broadcast (docs/go-live.md). Asks the gateway for a
// stream in the current call, opens the stream's own voice connection (websocket, UDP,
// its own DAVE group) and sends the broadcast's H.264 picture and Opus game sound.
#pragma once
#include <cJSON.h>

void stream_init(void);       // gives the broadcast (broadcast.h) its frame sink
int stream_start(void);       // in a connected call; 0 when asked, -1 with stream_error()
void stream_stop(void);
int stream_wait_stopped(int timeout_ms); // wait up to timeout_ms for active stream thread to exit
// Go Live on or off: the picture (broadcast.h) and Discord's side together. 0, or -1 with
// *why set (bc_error() or stream_error()).
int stream_golive(int on, const char **why);
// Gateway thread: the next op (18 create, 22 paused, 19 delete) to send, or NULL. Caller frees.
cJSON *stream_take_gateway(void);
int stream_gateway_pending(void); // ops queued for the gateway thread
void stream_forget_gateway(void);  // another account next: the last one's ops must not go out on it
// Gateway dispatch: STREAM_CREATE, STREAM_SERVER_UPDATE, STREAM_UPDATE, STREAM_DELETE.
void stream_on_dispatch(const char *type, cJSON *d);
const char *stream_state(void); // "off", "starting", "live", "error"
// Thread-local snapshot, valid until this thread calls stream_error() again.
const char *stream_error(void);
void stream_forget_error(void); // a call was joined or left: clear an old Go Live error
int stream_viewers(void);
