// Shared session status, written by login/gateway, read by the app (/api/state). Thread-safe.
#pragma once
#include <cJSON.h>

// The control API's version (ROADMAP.md, "Core API version"). Raise it on any
// change an older app could misread; the app refuses a core outside its range.
#define CORE_API_VERSION 6

void status_account_reset(void);
void status_session_begin(void); // new account/sign-in attempt; also sets state to starting
void status_state(const char *state); // "starting", "login", "scanned", "connecting", "ready", ...
void status_qr(const char *url);      // NULL clears
void status_user(const char *name, int guilds, int dms);
void status_event(void);              // count one gateway dispatch
void status_log(const char *line);    // keeps the last lines for the UI
void status_note(const char *note);   // why sign-in is stuck, for the app; NULL clears
void status_attempt(int n);           // reconnect attempts since the session was last up; 0 once it is
// Read-only registration check; NULL paths disable it on hosts. Checks are cached.
void status_reinstall_init(const char *registered_param, const char *package_param, int migrated);
// with_qr: the login QR (the key holder only); update: an "update" object to add (taken).
char *status_json(int with_qr, cJSON *update); // caller frees
