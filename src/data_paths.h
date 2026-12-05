// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Run before opening any private data. Paths are arguments so host tests use a sandbox.
// Never merges or overwrites a real legacy directory. Publishes one atomic rollback
// snapshot of allowlisted private files; incomplete staging copies retry after a crash.
enum { DATA_MIGRATED = 1, DATA_BOTH_EXIST = 2, DATA_COPY_FAILED = 4, DATA_FAILED = 8, DATA_COPIED = 16 };
int data_prepare(const char *legacy, const char *current);
// Best-effort startup after DATA_FAILED: keep current path, recover missing tokens/preferences.
void data_recover(const char *legacy, const char *current);

// True when data_prepare() succeeded and the rollback snapshot is verified complete.
static inline int data_rollback_ready(int prepare_flags)
{
    return !(prepare_flags & (DATA_FAILED | DATA_COPY_FAILED));
}

// After data_prepare and log_init, before private data consumers start. Paths are
// explicit for host tests. 0: both markers complete; 1: retry pending work next start.
// .cleanup-v1 covers general leftovers; .cleanup-v1-overlay covers the guarded tree.
int data_cleanup(const char *current, const char *legacy_probe,
                 const char *legacy_overlay, const char *assets);

// TV mute crash marker. action: -1 probe, 1 create durably, 0 remove after unmute.
// Returns 1 when present, 0 when absent, -1 on error. Uses full paths on PS5.
int data_tv_muted(const char *directory, int action);

// Bind the pre-per-user token and its rollback copy to the first migrating user.
int data_token_migrate(const char *current, const char *name);
void data_token_forget_legacy(const char *current, const char *rollback, const char *name);
