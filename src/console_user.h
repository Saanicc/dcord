// SPDX-License-Identifier: AGPL-3.0-or-later
// Who is on the console, as Dcord sees it. Remote Play Go Live can connect as a managed local
// user named "dcord-live-dummy"; while that user is in front, Dcord keeps acting for the last
// real user (call, Go Live, prefs, notifications, mic). Every consumer of "the console user"
// goes through here; only Remote Play transport code uses the dummy's own id.
#pragma once

#include <stdint.h>

#define CONSOLE_DUMMY_NAME "dcord-live-dummy"

// Sample UserService on the user watcher only; readers below never perform IPC.
void console_user_poll(void);
// Atomically read the cached effective user and identity generation.
void console_effective_snapshot(int32_t *user, uint32_t *generation);
// The sampled system foreground user, unchanged; -1 when unknown.
int32_t console_foreground_raw(void);
// The raw foreground user, except that the dummy maps to the last real user; -1 when unknown
// (including when the dummy is in front with no registered saved real user).
int32_t console_effective_user(void);
// The sampled managed dummy id (exact name match), or -1 when none has been found.
int32_t console_dummy_user(void);
// 1 when uid is the managed dummy.
int console_is_dummy(int32_t uid);
// Increments whenever the sampled effective user changes; lets other processes detect a switch.
uint32_t console_identity_generation(void);
