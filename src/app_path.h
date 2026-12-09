// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include <stddef.h>
#include <sys/stat.h>
#ifdef __cplusplus
extern "C" {
#endif
#define APP_PATH_CAP 256
int app_path_mount_match(const char *mount);
int app_path_mount_source(const char *source, size_t field_cap, char *out, size_t cap,
                          int (*stat_fn)(const char *, struct stat *));
// Follows mounts of path (on[i] -> from[i]) while the source is a valid app folder; hops taken.
int app_path_follow(char *path, size_t cap, const char *const *on, const char *const *from, int n,
                    size_t field_cap, int (*stat_fn)(const char *, struct stat *));
int app_path_candidate(unsigned index, char *out, size_t cap);
int app_path_valid(const char *path, int (*stat_fn)(const char *, struct stat *));
int app_path_refresh(void); // monotonic, at most once per two seconds
int app_path_resolved(void);
// Thread-local snapshot: /data/homebrew/PPSA99072 before resolution; host: .
// app_file/app_asset refresh at use time; this accessor does not refresh or perform I/O.
const char *app_dir(void);
const char *app_file(const char *name);
const char *app_asset(const char *name); // thread-local snapshot
#ifdef __cplusplus
}
#endif
