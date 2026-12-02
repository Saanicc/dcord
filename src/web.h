// Control port HTTP API. Every /api/ request but GET /api/state carries X-Discord-Native: 1
// and X-Core-Key: the per-boot key (core_key.h).
// LAN:        GET / (status page), GET /api/state, POST /api/quit (the app's Quit too)
// Local only: GET /api/chat, /api/events?since=N, /api/messages?channel=&guild=&before=,
//             POST /api/send {"channel","content","nonce"}, GET /api/mentions,
//             GET /api/image?url= (Discord CDN only), POST /api/ack {"channel","message"}
//             POST /api/prefs {"key": value, ...} (prefs.h), POST /api/signout, POST /api/reconnect,
//             GET /api/sticker-packs; /api/send also takes {"sticker": id}
#pragma once

// Serves until the listening socket stops working (the console aborts a process's
// sockets when the network goes down), then returns for the caller to listen again.
void web_serve(int listen_fd);
int web_app_on_screen(void); // the app asked something in the last few seconds
void web_app_close_tick(void); // user watcher: one reminder after the app's heartbeat stops
int core_sign_out(void);         // main.c: ends the session with Discord; 0 when it did
void core_quit(int forget_token); // main.c: teardown; only the web_begin_quit winner calls this
int web_begin_quit(void);         // publish quitting atomically; 1 for the sole teardown owner
void web_drain_requests(int timeout_ms); // wait for in-flight request handlers before teardown
void core_end_calls(void);        // main.c: stops Go Live (controller back) and leaves the call
