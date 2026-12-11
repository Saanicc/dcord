// SPDX-License-Identifier: AGPL-3.0-or-later
// Remote Play pairings for Go Live, one per console user. A pairing belongs to the PSN
// account it was made with and is always stored under that user's own uid (never remapped
// to the effective Discord owner). remoteplay-use holds the Go Live capture uid separately
// from the Discord account owner and may hold the managed dummy's uid (CONSOLE_DUMMY_NAME).
// Going live as the managed dummy never claims the player's physical controller; going live
// as the real user on screen takes the USB controller over; as another console user leaves
// the controller alone.
#pragma once
#include <stddef.h>
#include <stdint.h>

#define RP_MAX_USERS 16

typedef struct {
    int32_t id;
    char name[64];
    int has_account; // has a PSN account id: Remote Play needs one
    int paired;
    char console[64]; // the paired console's name
    long long since;  // when it was paired (unix seconds), 0 unknown
} rp_user;

void rp_init(const char *data_dir);
int rp_users(rp_user *out, int max);   // the console's users and their pairings; how many
int32_t rp_foreground(void);           // the user on screen, -1 unknown
// Pairs user (-1: the user on screen). pin NULL or "": the core gets a PIN from the
// console's Remote Play service, so the user types nothing; if the console refuses, the
// state turns "need_pin" and the Link Device PIN is asked for. 0 when started.
int rp_pair(int32_t user, const char *pin);
int rp_unpair(int32_t user);           // forgets it here (the console lists it until removed there)
int rp_use(int32_t user);              // the user Go Live runs as (may be the dummy uid); must be paired
int32_t rp_used(void);                 // -1 when nobody is paired
int rp_is_paired(int32_t user);        // 1 when user's own remoteplay-<uid>.bin exists
const char *rp_pair_state(void);       // "idle", "pairing", "paired", "need_pin" or "error"
const char *rp_pair_error(void);
// Error message when user has a zero NP account id (offline activation + reboot for the dummy).
const char *rp_zero_account_error(int32_t user);
// Persists host keys under user's own uid (0600) and updates remoteplay-use if none is set
// or user is the managed dummy. 0 on success.
int rp_save_pairing(int32_t user, const void *host, size_t size, const char *console_name, const char *user_name);
// For the session: the pairing (a ChiakiRegisteredHost of size bytes) and account id for
// a specific uid (rp_load_user) or the current rp_used() (rp_load); *foreground is 1 when
// that user is on screen and is not the managed dummy. 0 on success.
int rp_load_user(int32_t user, void *host, size_t size, uint64_t *account, int *foreground);
int rp_load(void *host, size_t size, uint64_t *account, int *foreground);
int rp_chiaki_ready(void); // chiaki's one-time init, shared with broadcast.c
