// SPDX-License-Identifier: AGPL-3.0-or-later
#include "data_paths.h"
#include "data_path_errors.h"
#include "log.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

// The snapshot is built privately, then published as a complete real directory.
// A receipt identifies our published inode if a crash precedes the final marker;
// an unrelated real legacy directory is never merged or overwritten.
#define ROLLBACK_MAX_BYTES (16 * 1024 * 1024)
#define ROLLBACK_MAX_ENTRIES 4096
typedef struct { size_t bytes; unsigned entries; } rollback_budget;

#define ROLLBACK_STAGE ".rollback-copy-v1-stage"
#define ROLLBACK_PENDING ".rollback-copy-v1-pending"
#define ROLLBACK_MARKER ".rollback-copy-v1"
static int cleanup_tree(int parent, const char *name, const char *where, int guards, unsigned depth);
static int cleanup_tree_limited(int parent, const char *name, const char *where, int guards, unsigned depth, unsigned *remaining);

// PS5 /data reports EPERM for some absent names as well as ENOENT.
static int path_absent(void)
{
    return data_path_absent_error(errno);
}

// Only for existence probes of names known to report EINVAL or no errno when missing on PS5.
static int path_lookup_absent(void)
{
    return data_path_lookup_absent_error(errno);
}

static int rollback_error(const char *call, const char *path)
{
    int error = errno;
    if (error)
        log_info_printf("data: rollback %s %s (errno %d); will retry", call, path, error);
    else
        log_info_printf("data: rollback %s %s (errno unknown); will retry", call, path);
    errno = error;
    return 0;
}

// PS5 libc's metadata/create/rename *at stubs can fail without setting errno.
// Use checked full paths for those operations and removal; retain descriptor-relative
// opens and their no-follow behavior. Clear errno before filesystem
// calls so a failure without errno cannot inherit ENOENT/EEXIST from an earlier call.
#define FS_CALL(call) (errno = 0, (call))

static int data_path(char *out, size_t size, const char *directory, const char *name)
{
    int n = snprintf(out, size, "%s/%s", directory, name);
    if (n >= 0 && (size_t)n < size)
        return 1;
    errno = ENAMETOOLONG;
    return rollback_error("build path", directory);
}

static int sync_dir_path(const char *directory)
{
    int dir_fd = FS_CALL(open(directory, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    if (dir_fd < 0)
        return -1;
    int ok = FS_CALL(fsync(dir_fd)) == 0;
    int error = errno;
    if (FS_CALL(close(dir_fd)) != 0) {
        if (ok) error = errno;
        ok = 0;
    }
    if (!ok) errno = error;
    return ok ? 0 : -1;
}

int data_tv_muted(const char *directory, int action)
{
    char path[1024];
    if (!data_path(path, sizeof path, directory, "tv-muted")) return -1;
    struct stat st;
    int present = FS_CALL(lstat(path, &st)) == 0;
    if (!present && !path_lookup_absent()) return -1;
    if (present && !S_ISREG(st.st_mode)) { errno = EINVAL; return -1; }
    if (action < 0) return present;
    if (!action) {
        if (!present) return 0; // Missing-path unlink can fail without errno on PS5.
        return FS_CALL(unlink(path)) == 0 ? 0 : -1;
    }
    // Always sync both the marker file and its containing directory before reporting
    // durable success, including retries after an earlier sync failure left the file visible.
    int fd = FS_CALL(open(path, O_WRONLY | O_CREAT | O_NOFOLLOW, 0600));
    if (fd < 0) return -1;
    int ok = FS_CALL(fstat(fd, &st)) == 0;
    int error = ok ? 0 : errno;
    if (ok && !S_ISREG(st.st_mode)) {
        ok = 0;
        error = EINVAL;
    }
    if (ok && FS_CALL(fsync(fd)) != 0) {
        ok = 0;
        error = errno;
    }
    if (FS_CALL(close(fd)) != 0) {
        if (ok) error = errno;
        ok = 0;
    }
    if (ok && sync_dir_path(directory) != 0) {
        ok = 0;
        error = errno;
    }
    if (!ok) errno = error;
    return ok ? 1 : -1;
}

static int cleanup_error(const char *call, const char *path)
{
    int error = errno;
    if (error)
        log_info_printf("cleanup: %s %s (errno %d); will retry", call, path, error);
    else
        log_info_printf("cleanup: %s %s (errno unknown); will retry", call, path);
    errno = error;
    return 0;
}

// A missing optional file is normal. On PS5 even unlinkat's missing-file failure
// can leave errno at zero, so inspect with lstat first and use path-based unlink.
// An unknown lookup/removal failure is never evidence that the file is absent.
static int removed_or_absent(const char *path)
{
    int error = errno;
    if (error == ENOENT) return 1;
    if (error == EPERM) {
        struct stat st;
        if (FS_CALL(lstat(path, &st)) != 0 && errno == ENOENT)
            return 1;
    }
    errno = error;
    return 0;
}

static int unlink_optional(const char *path, const char *what)
{
    struct stat st;
    if (FS_CALL(lstat(path, &st)) != 0)
        return path_absent() ? 1 : rollback_error("lstat optional removal", path);
    if (FS_CALL(unlink(path)) == 0 || removed_or_absent(path))
        return 1;
    return rollback_error(what, path);
}

static int cleanup_absent(const char *where, const char *name)
{
    // Remember absent allowlisted paths for this process, including retries and
    // the lock check followed by unlink. Completion markers handle later starts.
    static char reported[32][1024];
    static size_t count;
    char path[1024];
    snprintf(path, sizeof path, "%s%s%s", where, *name ? "/" : "", name);
    for (size_t i = 0; i < count; i++)
        if (!strcmp(reported[i], path))
            return 1;
    if (count < sizeof reported / sizeof *reported)
        snprintf(reported[count++], sizeof *reported, "%s", path);
    log_info_printf("cleanup: %s not present", path);
    return 1;
}

static int rollback_selected(const char *name)
{
    size_t n = strlen(name);
    return !strcmp(name, "token") || !strncmp(name, "token-", 6) ||
           !strcmp(name, "prefs") || !strncmp(name, "prefs-", 6) ||
           !strcmp(name, "bt") || !strcmp(name, "remoteplay-use") || !strcmp(name, "update-bad") ||
           (n >= 15 && !strncmp(name, "remoteplay-", 11) &&
            (!strcmp(name + n - 4, ".bin") || !strcmp(name + n - 4, ".txt")));
}

static int rollback_file(int source, int target, const char *name, mode_t mode, const char *path, const char *stage_path, const char *stage_where, rollback_budget *budget)
{
    char temp[64], temp_path[1100];
    int in = FS_CALL(openat(source, name, O_RDONLY | O_NONBLOCK | O_NOFOLLOW));
    if (in < 0)
        return rollback_error("openat source", path);
    struct stat st;
    int ok = FS_CALL(fstat(in, &st)) == 0;
    if (!ok)
        rollback_error("fstat source", path);
    else if (!S_ISREG(st.st_mode)) {
        errno = EINVAL;
        ok = rollback_error("validate regular source", path);
    }
    if (ok && (st.st_size < 0 || (uint64_t)st.st_size > budget->bytes)) {
        errno = EFBIG;
        ok = rollback_error("copy size limit", path);
    }
    int out = -1;
    if (ok) {
        for (unsigned i = 0; i < 128; i++) {
            snprintf(temp, sizeof temp, ".rollback-copy-file-%u.tmp", i);
            if (!strcmp(temp, name))
                continue;
            snprintf(temp_path, sizeof temp_path, "%s/%s", stage_where, temp);
            out = FS_CALL(openat(target, temp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600));
            if (out >= 0 || errno != EEXIST)
                break;
        }
        if (out < 0)
            ok = rollback_error("openat stage temporary file", temp_path);
    }
    char buffer[16384];
    while (ok) {
        size_t want = budget->bytes < sizeof buffer ? budget->bytes + 1 : sizeof buffer;
        ssize_t n = FS_CALL(read(in, buffer, want));
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0) {
            ok = rollback_error("read source", path);
            break;
        }
        if (!n)
            break;
        if ((size_t)n > budget->bytes) {
            errno = EFBIG;
            ok = rollback_error("copy size limit", path);
            break;
        }
        budget->bytes -= (size_t)n;
        ssize_t at = 0;
        while (at < n) {
            ssize_t w = FS_CALL(write(out, buffer + at, (size_t)(n - at)));
            if (w < 0 && errno == EINTR)
                continue;
            if (w <= 0) {
                if (!w) errno = EIO;
                ok = rollback_error("write stage", temp_path);
                break;
            }
            at += w;
        }
    }
    if (FS_CALL(close(in)) != 0)
        ok = rollback_error("close source", path);
    if (ok && FS_CALL(chmod(temp_path, mode)) != 0)
        ok = rollback_error("chmod stage", temp_path);
    if (ok && FS_CALL(fsync(out)) != 0)
        ok = rollback_error("fsync stage file", temp_path);
    if (out >= 0 && FS_CALL(close(out)) != 0)
        ok = rollback_error("close stage file", temp_path);
    if (ok && FS_CALL(rename(temp_path, stage_path)) != 0)
        ok = rollback_error("rename stage file", stage_path);
    if (ok && FS_CALL(fsync(target)) != 0)
        ok = rollback_error("fsync stage directory", stage_where);
    if (!ok && out >= 0)
        unlink_optional(temp_path, "unlink stage temporary file");
    return ok;
}

static int rollback_entries(int source, int target, int all, unsigned depth, const char *where, const char *stage_where, rollback_budget *budget)
{
    if (depth >= 16) {
        errno = ELOOP;
        return rollback_error("copy depth", where);
    }
    int scan = FS_CALL(openat(source, ".", O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    DIR *dir = scan >= 0 ? FS_CALL(fdopendir(scan)) : NULL;
    if (!dir) {
        rollback_error(scan < 0 ? "openat source directory" : "fdopendir source", where);
        if (scan >= 0) FS_CALL(close(scan));
        return 0;
    }
    // Keep the staging inode and valid subdirectories. Prune stale, excluded,
    // and interrupted temporary entries before refreshing the selected files.
    int target_scan = FS_CALL(openat(target, ".", O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    DIR *existing = target_scan >= 0 ? FS_CALL(fdopendir(target_scan)) : NULL;
    int ok = existing != NULL;
    if (!ok) {
        rollback_error(target_scan < 0 ? "openat stage directory" : "fdopendir stage", stage_where);
        if (target_scan >= 0) FS_CALL(close(target_scan));
    }
    while (ok) {
        errno = 0;
        struct dirent *entry = readdir(existing);
        if (!entry) {
            if (errno) ok = rollback_error("readdir stage", stage_where);
            break;
        }
        const char *name = entry->d_name;
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        if (!budget->entries) {
            errno = EFBIG;
            ok = rollback_error("copy entry limit", stage_where);
            break;
        }
        budget->entries--;
        char path[1024], stage_path[1024];
        if (snprintf(path, sizeof path, "%s/%s", where, name) >= (int)sizeof path ||
            snprintf(stage_path, sizeof stage_path, "%s/%s", stage_where, name) >= (int)sizeof stage_path) {
            errno = ENAMETOOLONG;
            ok = rollback_error("prune path", stage_where);
            break;
        }
        struct stat from, to;
        int selected = all || rollback_selected(name);
        int found = selected && FS_CALL(lstat(path, &from)) == 0;
        if (selected && !found && !path_absent()) {
            ok = rollback_error("lstat source while pruning", path);
            break;
        }
        if (FS_CALL(lstat(stage_path, &to)) != 0) {
            ok = rollback_error("lstat stage", stage_path);
            break;
        }
        if (!found || (from.st_mode & S_IFMT) != (to.st_mode & S_IFMT))
            ok = cleanup_tree_limited(target, name, stage_where, 0, depth, &budget->entries);
    }
    if (existing && FS_CALL(closedir(existing)) != 0)
        ok = rollback_error("closedir stage", stage_where);
    while (ok) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            if (errno) ok = rollback_error("readdir source", where);
            break;
        }
        const char *name = entry->d_name;
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        if (!budget->entries) {
            errno = EFBIG;
            ok = rollback_error("copy entry limit", where);
            break;
        }
        budget->entries--;
        if (!all && !rollback_selected(name)) continue;
        char path[1024], stage_path[1024];
        if (snprintf(stage_path, sizeof stage_path, "%s/%s", stage_where, name) >= (int)sizeof stage_path ||
            snprintf(path, sizeof path, "%s/%s", where, name) >= (int)sizeof path) {
            errno = ENAMETOOLONG;
            ok = rollback_error("copy path", where);
            break;
        }
        struct stat st;
        if (FS_CALL(lstat(path, &st)) != 0) {
            ok = rollback_error("lstat source", path);
            break;
        }
        if (S_ISDIR(st.st_mode) && (all || !strcmp(name, "bt"))) {
            if (FS_CALL(mkdir(stage_path, 0700)) != 0 && errno != EEXIST) {
                ok = rollback_error("mkdir stage", stage_path);
                break;
            }
            int from = FS_CALL(openat(source, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
            if (from < 0) ok = rollback_error("openat source directory", path);
            int to = FS_CALL(openat(target, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
            if (to < 0) ok = rollback_error("openat stage directory", stage_path);
            if (ok) ok = rollback_entries(from, to, 1, depth + 1, path, stage_path, budget);
            if (ok && FS_CALL(chmod(stage_path, st.st_mode & 0777)) != 0) ok = rollback_error("chmod stage directory", stage_path);
            if (ok && FS_CALL(fsync(to)) != 0) ok = rollback_error("fsync stage directory", stage_path);
            if (from >= 0 && FS_CALL(close(from)) != 0) ok = rollback_error("close source directory", path);
            if (to >= 0 && FS_CALL(close(to)) != 0) ok = rollback_error("close stage directory", stage_path);
        } else if (S_ISREG(st.st_mode) && (all || strcmp(name, "bt"))) {
            mode_t mode = !all && (!strcmp(name, "token") || !strncmp(name, "token-", 6)) ? 0600 : st.st_mode & 0777;
            ok = rollback_file(source, target, name, mode, path, stage_path, stage_where, budget);
        } else {
            errno = EINVAL;
            ok = rollback_error("validate source type", path);
        }
    }
    if (FS_CALL(closedir(dir)) != 0) ok = rollback_error("closedir source", where);
    if (ok && FS_CALL(fsync(target)) != 0) ok = rollback_error("fsync stage directory", stage_where);
    return ok;
}

// Completion files become visible only after their contents have been synced.
static int atomic_record(int root, const char *where, const char *name, const char *temp, const char *text, size_t size)
{
    char path[1024], temp_path[1024];
    if (!data_path(path, sizeof path, where, name) || !data_path(temp_path, sizeof temp_path, where, temp))
        return 0;
    if (!unlink_optional(temp_path, "unlink record temporary file"))
        return 0;
    int fd = FS_CALL(openat(root, temp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600));
    if (fd < 0) return rollback_error("openat record temporary file", temp_path);
    size_t at = 0;
    int ok = 1;
    while (at < size) {
        ssize_t n = FS_CALL(write(fd, text + at, size - at));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            if (!n) errno = EIO;
            ok = rollback_error("write record", temp_path);
            break;
        }
        at += (size_t)n;
    }
    if (ok && FS_CALL(fsync(fd)) != 0) ok = rollback_error("fsync record", temp_path);
    if (FS_CALL(close(fd)) != 0) ok = rollback_error("close record", temp_path);
    if (ok && FS_CALL(rename(temp_path, path)) != 0) ok = rollback_error("rename record", path);
    if (ok && FS_CALL(fsync(root)) != 0) ok = rollback_error("fsync record directory", where);
    if (!ok)
        unlink_optional(temp_path, "unlink record temporary file");
    return ok;
}

static int rollback_marker_present(const char *where)
{
    char path[1024];
    if (!data_path(path, sizeof path, where, ROLLBACK_MARKER)) return -1;
    struct stat st;
    if (FS_CALL(lstat(path, &st)) == 0) {
        if (S_ISREG(st.st_mode)) return 1;
        errno = EINVAL;
        rollback_error("validate marker type", path);
        return -1;
    }
    if (!path_absent()) {
        rollback_error("lstat marker", path);
        return -1;
    }
    return 0;
}

static int rollback_mark(int root, const char *where)
{
    return atomic_record(root, where, ROLLBACK_MARKER, ".rollback-copy-marker.tmp", "", 0);
}

static int rollback_owned(int root, const struct stat *legacy, const char *where)
{
    char path[1024];
    if (!data_path(path, sizeof path, where, ROLLBACK_PENDING)) return 0;
    char text[128] = {0}, extra;
    int fd = FS_CALL(openat(root, ROLLBACK_PENDING, O_RDONLY | O_NONBLOCK | O_NOFOLLOW));
    if (fd < 0) {
        if (!path_absent()) rollback_error("openat receipt", path);
        return 0;
    }
    struct stat st;
    int ok = FS_CALL(fstat(fd, &st)) == 0;
    if (!ok) rollback_error("fstat receipt", path);
    else if (!S_ISREG(st.st_mode)) {
        errno = EINVAL;
        ok = rollback_error("validate receipt type", path);
    }
    ssize_t n = -1;
    if (ok) {
        do { n = FS_CALL(read(fd, text, sizeof text - 1)); } while (n < 0 && errno == EINTR);
        if (n < 0) ok = rollback_error("read receipt", path);
    }
    if (FS_CALL(close(fd)) != 0) ok = rollback_error("close receipt", path);
    if (!ok) return 0;
    uintmax_t device, inode;
    if (n <= 0 || sscanf(text, "%ju %ju %c", &device, &inode, &extra) != 2) {
        errno = EINVAL;
        return rollback_error("parse receipt", path);
    }
    return device == (uintmax_t)legacy->st_dev && inode == (uintmax_t)legacy->st_ino;
}

static int rollback_receipt(int root, int stage, const char *where)
{
    char path[1024];
    if (!data_path(path, sizeof path, where, ROLLBACK_STAGE)) return 0;
    struct stat st;
    if (FS_CALL(fstat(stage, &st)) != 0)
        return rollback_error("fstat stage receipt", path);
    char text[128];
    int n = snprintf(text, sizeof text, "%ju %ju\n", (uintmax_t)st.st_dev, (uintmax_t)st.st_ino);
    return atomic_record(root, where, ROLLBACK_PENDING, ".rollback-copy-receipt.tmp", text, (size_t)n);
}

// Staging is ours, never the live rollback directory. Make read-only copied BT
// subdirectories writable before completing an interrupted staging attempt.
static int rollback_stage_writable(int parent, const char *name, unsigned depth, const char *where)
{
    char path[1024];
    if (snprintf(path, sizeof path, "%s/%s", where, name) >= (int)sizeof path) {
        errno = ENAMETOOLONG;
        return rollback_error("stage path", where);
    }
    struct stat st;
    if (FS_CALL(lstat(path, &st)) != 0)
        return path_absent() ? 1 : rollback_error("lstat stage", path);
    if (!S_ISDIR(st.st_mode))
        return 1; // A non-directory stage is rejected by the no-follow open below.
    if (depth >= 16) {
        errno = ELOOP;
        return rollback_error("stage depth", path);
    }
    int fd = FS_CALL(openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    if (fd < 0) return rollback_error("openat stage", path);
    if (FS_CALL(chmod(path, 0700)) != 0) {
        rollback_error("chmod stage", path);
        FS_CALL(close(fd));
        return 0;
    }
    DIR *dir = FS_CALL(fdopendir(fd));
    if (!dir) {
        rollback_error("fdopendir stage", path);
        FS_CALL(close(fd));
        return 0;
    }
    int ok = 1;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            if (errno) ok = rollback_error("readdir stage", path);
            break;
        }
        if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, "..") &&
            !rollback_stage_writable(fd, entry->d_name, depth + 1, path))
            ok = 0;
    }
    if (FS_CALL(closedir(dir)) != 0) ok = rollback_error("closedir stage", path);
    return ok;
}

static int rollback_sync_parent(const char *path)
{
    char parent[512];
    if (snprintf(parent, sizeof parent, "%s", path) >= (int)sizeof parent) {
        errno = ENAMETOOLONG;
        return rollback_error("parent path", path);
    }
    char *slash = strrchr(parent, '/');
    if (!slash || slash == parent) {
        errno = EINVAL;
        return rollback_error("parent path", path);
    }
    *slash = 0;
    int fd = FS_CALL(open(parent, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    if (fd < 0) return rollback_error("open parent", parent);
    int ok = 1;
    if (FS_CALL(fsync(fd)) != 0) ok = rollback_error("fsync parent", parent);
    if (FS_CALL(close(fd)) != 0) ok = rollback_error("close parent", parent);
    return ok;
}

static int rollback_publish(const char *legacy, const char *current, int root, int replace_link)
{
    char stage_path[1024], receipt_path[1024];
    if (!data_path(stage_path, sizeof stage_path, current, ROLLBACK_STAGE) ||
        !data_path(receipt_path, sizeof receipt_path, current, ROLLBACK_PENDING))
        return 0;
    if (!rollback_stage_writable(root, ROLLBACK_STAGE, 0, current))
        return 0;
    if (FS_CALL(mkdir(stage_path, 0700)) != 0 && errno != EEXIST)
        return rollback_error("mkdir stage", stage_path);
    int stage = FS_CALL(openat(root, ROLLBACK_STAGE, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    if (stage < 0) return rollback_error("openat stage", stage_path);
    rollback_budget budget = {ROLLBACK_MAX_BYTES, ROLLBACK_MAX_ENTRIES};
    int ok = rollback_entries(root, stage, 0, 0, current, stage_path, &budget) && rollback_receipt(root, stage, current);
    if (FS_CALL(close(stage)) != 0) ok = rollback_error("close stage", stage_path);
    if (!ok) return 0;
    // Do not remove the dev-build symlink until the complete snapshot is ready.
    struct stat old;
    if (FS_CALL(lstat(legacy, &old)) == 0) {
        struct stat linked, source;
        if (!replace_link || !S_ISLNK(old.st_mode)) {
            errno = EEXIST;
            return rollback_error("refuse existing legacy path", legacy);
        }
        if (FS_CALL(stat(legacy, &linked)) != 0) return rollback_error("stat legacy symlink target", legacy);
        if (FS_CALL(fstat(root, &source)) != 0) return rollback_error("fstat current", current);
        if (linked.st_dev != source.st_dev || linked.st_ino != source.st_ino) {
            errno = EINVAL;
            return rollback_error("validate legacy symlink target", legacy);
        }
        if (FS_CALL(unlink(legacy)) != 0 && !path_absent()) return rollback_error("unlink legacy symlink", legacy);
    } else if (!path_lookup_absent()) {
        return rollback_error("lstat legacy", legacy);
    }
    // Both production paths are on /data. Publish only the complete synced stage.
    if (FS_CALL(rename(stage_path, legacy)) != 0)
        return rollback_error("rename " ROLLBACK_STAGE " to", legacy);
    if (!rollback_sync_parent(legacy)) return 0;
    if (FS_CALL(fsync(root)) != 0) return rollback_error("fsync current", current);
    if (!rollback_mark(root, current)) return 0;
    if (!unlink_optional(receipt_path, "unlink receipt"))
        return 0;
    if (FS_CALL(fsync(root)) != 0) return rollback_error("fsync current after receipt removal", current);
    return 1;
}

int data_prepare(const char *legacy, const char *current)
{
    struct stat before, now;
    int result = 0;
    int have_old = FS_CALL(lstat(legacy, &before)) == 0;
    if (!have_old && !path_lookup_absent()) {
        rollback_error("lstat legacy", legacy);
        return DATA_FAILED;
    }
    if (FS_CALL(lstat(current, &now)) != 0) {
        if (!path_lookup_absent()) {
            rollback_error("lstat current", current);
            return DATA_FAILED;
        }
        if (have_old && S_ISDIR(before.st_mode)) {
            if (FS_CALL(rename(legacy, current)) != 0) {
                rollback_error("rename legacy to", current);
                return DATA_FAILED;
            }
            result |= DATA_MIGRATED;
            have_old = 0;
        } else if (FS_CALL(mkdir(current, 0700)) != 0 && errno != EEXIST) {
            rollback_error("mkdir current", current);
            return DATA_FAILED;
        }
        if (FS_CALL(lstat(current, &now)) != 0) {
            rollback_error("lstat current", current);
            return result | DATA_FAILED;
        }
    }
    if (!S_ISDIR(now.st_mode))
        return result | DATA_FAILED;
    int root = FS_CALL(open(current, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    if (root < 0) {
        rollback_error("open current", current);
        return result | DATA_COPY_FAILED;
    }
    int marker = rollback_marker_present(current);
    if (marker < 0)
        result |= DATA_COPY_FAILED;
    if (have_old && S_ISDIR(before.st_mode)) {
        result |= DATA_BOTH_EXIST; // includes a completed snapshot and rollback writes: never overwrite
        if (!marker && rollback_owned(root, &before, current)) {
            // Publication was atomic and complete; only its final marker was interrupted.
            if (rollback_sync_parent(legacy) && rollback_mark(root, current)) {
                result |= DATA_COPIED;
                marker = 1;
            } else
                result |= DATA_COPY_FAILED;
        }
        if (marker == 1) {
            char receipt_path[1024];
            if (!data_path(receipt_path, sizeof receipt_path, current, ROLLBACK_PENDING) ||
                !unlink_optional(receipt_path, "unlink receipt")) {
                result |= DATA_COPY_FAILED;
            }
        }
    } else {
        int ours = !have_old;
        if (have_old && S_ISLNK(before.st_mode)) {
            struct stat linked;
            ours = FS_CALL(stat(legacy, &linked)) == 0 && linked.st_dev == now.st_dev && linked.st_ino == now.st_ino;
        }
        if (!ours)
            result |= DATA_BOTH_EXIST | DATA_COPY_FAILED;
        else if (marker < 0)
            result |= DATA_COPY_FAILED;
        else if (!marker || have_old) {
            if (rollback_publish(legacy, current, root, have_old))
                result |= DATA_COPIED;
            else
                result |= DATA_COPY_FAILED;
        }
    }
    if (FS_CALL(close(root)) != 0) {
        rollback_error("close current", current);
        result |= DATA_COPY_FAILED;
    }
    return result;
}

void data_recover(const char *legacy, const char *current)
{
    if (FS_CALL(mkdir(current, 0700)) != 0 && errno != EEXIST)
        log_info_printf("data: CANNOT create %s (errno %d); continuing without rollback", current, errno);
    struct stat st;
    if (FS_CALL(lstat(current, &st)) != 0 || !S_ISDIR(st.st_mode)) {
        log_info_printf("data: %s IS NOT AN ACCESSIBLE DIRECTORY; continuing without rollback", current);
        return;
    }
    int target = FS_CALL(open(current, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    DIR *source = opendir(legacy);
    if (target < 0 || !source) {
        if (target >= 0) close(target);
        if (source) closedir(source);
        return;
    }
    rollback_budget budget = {ROLLBACK_MAX_BYTES, ROLLBACK_MAX_ENTRIES};
    for (struct dirent *e; budget.entries && (e = readdir(source));) {
        const char *name = e->d_name;
        // The same private set as the rollback snapshot: sign-ins, settings, BT bonds, Remote Play pairing.
        if (!rollback_selected(name)) continue;
        budget.entries--;
        char from[1024], to[1024];
        if (!data_path(from, sizeof from, legacy, name) || !data_path(to, sizeof to, current, name)) continue;
        if (FS_CALL(lstat(to, &st)) == 0 || !path_lookup_absent()) continue;
        if (FS_CALL(lstat(from, &st)) != 0) continue;
        if (S_ISDIR(st.st_mode) && !strcmp(name, "bt")) {
            if (FS_CALL(mkdir(to, 0700)) != 0) continue;
            int in = FS_CALL(openat(dirfd(source), name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
            int out = FS_CALL(openat(target, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
            if (in >= 0 && out >= 0)
                (void)rollback_entries(in, out, 1, 1, from, to, &budget);
            if (in >= 0) close(in);
            if (out >= 0) close(out);
        } else if (S_ISREG(st.st_mode)) {
            if (!strcmp(name, "token")) {
                // A console user already claimed the shared sign-in (renamed to token-<user>).
                // Bringing it back would let a different user claim the same account.
                char owner[1024];
                struct stat claim;
                if (!data_path(owner, sizeof owner, current, ".legacy-token-owner")) continue;
                if (FS_CALL(lstat(owner, &claim)) == 0 || !path_lookup_absent()) {
                    log_info_printf("data: legacy sign-in already claimed; not recovered");
                    continue;
                }
            }
            mode_t mode = !strcmp(name, "token") || !strncmp(name, "token-", 6) ? 0600 : st.st_mode & 0777;
            (void)rollback_file(dirfd(source), target, name, mode, from, to, current, &budget);
        }
    }
    closedir(source);
    close(target);
}

int data_token_migrate(const char *current, const char *name)
{
    char legacy[1024], target[1024];
    if (!data_path(legacy, sizeof legacy, current, "token") ||
        !data_path(target, sizeof target, current, name)) return -1;
    struct stat st;
    if (FS_CALL(lstat(legacy, &st)) != 0 || !S_ISREG(st.st_mode)) return -1;
    int root = FS_CALL(open(current, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    if (root < 0) return -1;
    // Save ownership before the rename so a restart cannot lose the association.
    int ok = atomic_record(root, current, ".legacy-token-owner", ".legacy-token-owner.tmp", name, strlen(name));
    if (ok) ok = FS_CALL(rename(legacy, target)) == 0;
    if (ok) ok = FS_CALL(fsync(root)) == 0;
    if (FS_CALL(close(root)) != 0) ok = 0;
    return ok ? 0 : -1;
}

void data_token_forget_legacy(const char *current, const char *rollback, const char *name)
{
    char path[1024], owner[32];
    if (!data_path(path, sizeof path, current, ".legacy-token-owner")) return;
    int fd = FS_CALL(open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW));
    if (fd < 0) return;
    ssize_t n = FS_CALL(read(fd, owner, sizeof owner));
    FS_CALL(close(fd));
    if (n != (ssize_t)strlen(name) || memcmp(owner, name, (size_t)n)) return;
    if (!data_path(path, sizeof path, current, "token")) return;
    struct stat st;
    // A failed migration can leave a receipt. Never discard a still-unclaimed token.
    if (FS_CALL(lstat(path, &st)) == 0 || !path_absent()) return;
    if (data_path(path, sizeof path, rollback, "token"))
        unlink_optional(path, "unlink legacy token");
}

// Cleanup is intentionally an allowlist: never sweep private data or follow symlinks.
static int cleanup_unlink(const char *name, const char *where)
{
    char path[1024];
    if (!data_path(path, sizeof path, where, name)) return 0;
    struct stat st;
    if (FS_CALL(lstat(path, &st)) != 0) {
        if (path_absent() || (path_lookup_absent() &&
            (!strcmp(name, "vpad-probe.lock") || !strcmp(name, "ds5-usb.lock"))))
            return cleanup_absent(where, name);
        return cleanup_error("lstat optional removal", path);
    }
    if (FS_CALL(unlink(path)) == 0) {
        log_info_printf("cleanup: removed %s/%s", where, name);
        return 1;
    }
    if (removed_or_absent(path))
        return cleanup_absent(where, name);
    return cleanup_error("unlink", path);
}

static int cleanup_tree(int parent, const char *name, const char *where, int guards, unsigned depth)
{
    unsigned remaining = ROLLBACK_MAX_ENTRIES;
    return cleanup_tree_limited(parent, name, where, guards, depth, &remaining);
}

static int cleanup_tree_limited(int parent, const char *name, const char *where, int guards, unsigned depth, unsigned *remaining)
{
    if (!*remaining) {
        errno = EFBIG;
        return cleanup_error("entry limit", where);
    }
    --*remaining;
    char path[1024];
    if (!data_path(path, sizeof path, where, name))
        return 0;
    struct stat st;
    if (FS_CALL(lstat(path, &st)) != 0) {
        if (path_absent())
            return cleanup_absent(where, name);
        return cleanup_error("lstat", path);
    }
    if (!S_ISDIR(st.st_mode))
        return cleanup_unlink(name, where); // unlink a symlink, never its target
    if (depth >= 16) {
        log_info_printf("cleanup: tree too deep under %s; leaving remainder for manual review", where);
        return 0;
    }
    int child = FS_CALL(openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    DIR *entries = child >= 0 ? FS_CALL(fdopendir(child)) : NULL;
    if (!entries) {
        if (child < 0 && path_absent())
            return cleanup_absent(where, name);
        cleanup_error(child < 0 ? "openat" : "fdopendir", path);
        if (child >= 0)
            FS_CALL(close(child));
        return 0;
    }
    int ok = 1;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(entries);
        if (!entry) {
            if (errno) {
                ok = cleanup_error("readdir", path);
            }
            break;
        }
        const char *n = entry->d_name;
        if (!strcmp(n, ".") || !strcmp(n, "..") ||
            (guards && (!strcmp(n, "parent.lock") || !strcmp(n, "worker.lock"))))
            continue;
        if (!cleanup_tree_limited(child, n, path, 0, depth + 1, remaining))
            ok = 0;
        if (!*remaining)
            break;
    }
    // Keep the old overlay's locked inodes in place until every other entry is gone.
    if (ok && guards) {
        ok = cleanup_unlink("parent.lock", path);
        if (!cleanup_unlink("worker.lock", path))
            ok = 0;
    }
    if (FS_CALL(closedir(entries)) != 0)
        ok = cleanup_error("closedir", path);
    if (!ok)
        return 0;
    if (FS_CALL(rmdir(path)) == 0) {
        log_info_printf("cleanup: removed directory %s", path);
        return 1;
    }
    if (removed_or_absent(path))
        return cleanup_absent(where, name);
    return cleanup_error("rmdir", path);
}

// Open only the named tree's parent; recursive deletion never follows child symlinks.
static int cleanup_external_tree(const char *path)
{
    char parent[512];
    if (snprintf(parent, sizeof parent, "%s", path) >= (int)sizeof parent)
        return 0;
    char *name = strrchr(parent, '/');
    if (!name || name == parent || !name[1])
        return 0;
    *name++ = 0;
    int dir = FS_CALL(open(parent, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    if (dir < 0) {
        if (path_absent()) return cleanup_absent(parent, name);
        return cleanup_error("open parent", parent);
    }
    int ok = cleanup_tree(dir, name, parent, 0, 0);
    if (ok && FS_CALL(fsync(dir)) != 0)
        ok = cleanup_error("fsync", parent);
    if (FS_CALL(close(dir)) != 0)
        ok = cleanup_error("close", parent);
    return ok;
}

static int cleanup_move_log(const char *name, const char *target, const char *current)
{
    char path[1024], destination_path[1024], logs_path[1024];
    if (!data_path(path, sizeof path, current, name) ||
        !data_path(logs_path, sizeof logs_path, current, "logs") ||
        !data_path(destination_path, sizeof destination_path, logs_path, target))
        return 0;
    struct stat st;
    if (FS_CALL(lstat(path, &st)) != 0) {
        if (path_absent())
            return cleanup_absent(current, name);
        return cleanup_error("lstat", path);
    }
    if (!S_ISREG(st.st_mode)) {
        log_info_printf("cleanup: refusing non-regular legacy log %s/%s; will retry", current, name);
        return 0;
    }
    struct stat destination;
    if (FS_CALL(lstat(destination_path, &destination)) == 0) {
        if (!S_ISREG(destination.st_mode)) {
            errno = EINVAL;
            return cleanup_error("validate destination log", destination_path);
        }
        log_info_printf("cleanup: logs/%s already exists; removing obsolete %s/%s", target, current, name);
        return cleanup_unlink(name, current);
    }
    if (!path_absent()) {
        return cleanup_error("lstat", destination_path);
    }
    if (FS_CALL(rename(path, destination_path)) != 0)
        return cleanup_error("rename", path);
    log_info_printf("cleanup: kept %s/%s as logs/%s", current, name, target);
    return 1;
}

// Return an fd held until deletion finishes, -1 if absent, -2 if busy/unsure.
static int cleanup_lock(int dir, const char *name, const char *where, int create)
{
    char path[1024];
    if (!data_path(path, sizeof path, where, name)) return -2;
    struct stat st;
    if (FS_CALL(lstat(path, &st)) != 0) {
        // These two old guard names can report EINVAL when absent on PS5.
        // Scope that exception to the existence probe, never fstat/type/flock failures.
        int absent = path_absent() || (path_lookup_absent() && !create &&
                     (!strcmp(name, "vpad-probe.lock") || !strcmp(name, "ds5-usb.lock")));
        if (!absent) { cleanup_error("lstat guard", path); return -2; }
        if (!create) { cleanup_absent(where, name); return -1; }
    } else if (!S_ISREG(st.st_mode)) {
        errno = EINVAL;
        cleanup_error("validate guard type", path);
        return -2;
    }
    int fd = FS_CALL(openat(dir, name, O_RDWR | O_NONBLOCK | O_NOFOLLOW | (create ? O_CREAT : 0), 0600));
    if (fd < 0) {
        if (!create && path_absent()) {
            cleanup_absent(where, name);
            return -1;
        }
        cleanup_error("openat guard", path);
        return -2;
    }
    int ok = FS_CALL(fstat(fd, &st)) == 0;
    if (!ok) cleanup_error("fstat guard", path);
    else if (!S_ISREG(st.st_mode)) {
        errno = EINVAL;
        ok = cleanup_error("validate guard type", path);
    } else if (FS_CALL(flock(fd, LOCK_EX | LOCK_NB)) != 0)
        ok = cleanup_error("flock guard", path);
    if (!ok) {
        FS_CALL(close(fd));
        return -2;
    }
    log_info_printf("cleanup: acquired guard %s/%s", where, name);
    return fd;
}

static int cleanup_marker(const char *where, const char *name)
{
    char path[1024];
    if (!data_path(path, sizeof path, where, name)) return -1;
    struct stat st;
    if (FS_CALL(lstat(path, &st)) == 0) {
        if (S_ISREG(st.st_mode)) return 1;
        errno = EINVAL;
        cleanup_error("validate marker type", path);
        return -1;
    }
    if (path_absent()) return 0;
    cleanup_error("lstat marker", path);
    return -1;
}

static int cleanup_mark(int root, const char *where, const char *name)
{
    char temp[128];
    snprintf(temp, sizeof temp, "%s.tmp", name);
    if (!atomic_record(root, where, name, temp, "", 0))
        return 0;
    log_info_printf("cleanup: completed %s", name);
    return 1;
}

static int cleanup_general(int root, const char *current, const char *probe, const char *assets)
{
    char logs_path[1024];
    if (!data_path(logs_path, sizeof logs_path, current, "logs")) return 0;
    int ok = 1;
    if (FS_CALL(mkdir(logs_path, 0700)) == 0)
        log_info_printf("cleanup: created %s/logs", current);
    else if (errno != EEXIST)
        ok = cleanup_error("mkdir", logs_path);
    int logs = FS_CALL(openat(root, "logs", O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    if (logs < 0) {
        ok = cleanup_error("openat", logs_path);
    } else {
        if (!cleanup_move_log("capture.log", "capture.log", current))
            ok = 0;
        if (!cleanup_move_log("capture.log.prev", "capture.prev.log", current))
            ok = 0;
        if (FS_CALL(fsync(logs)) != 0)
            ok = cleanup_error("fsync", logs_path);
        if (FS_CALL(close(logs)) != 0)
            ok = cleanup_error("close", logs_path);
    }
    const char *obsolete[] = {"vpad-probe.log", "usb-audio-probe.log", "usb-audio-probe.wav", "controller-audio.log"};
    for (size_t i = 0; i < sizeof obsolete / sizeof *obsolete; i++)
        if (!cleanup_unlink(obsolete[i], current))
            ok = 0;
    int scan = FS_CALL(openat(root, ".", O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    DIR *entries = scan >= 0 ? FS_CALL(fdopendir(scan)) : NULL;
    if (!entries) {
        ok = cleanup_error(scan < 0 ? "openat" : "fdopendir", current);
        if (scan >= 0)
            FS_CALL(close(scan));
    } else {
        for (;;) {
            errno = 0;
            struct dirent *entry = readdir(entries);
            if (!entry) {
                if (errno)
                    ok = cleanup_error("readdir", current);
                break;
            }
            const char *name = entry->d_name;
            size_t length = strlen(name);
            // Exact equivalent of vpad-usb-*.log for a single directory entry.
            if (length >= 13 && !strncmp(name, "vpad-usb-", 9) && !strcmp(name + length - 4, ".log") &&
                !cleanup_unlink(name, current))
                ok = 0;
        }
        if (FS_CALL(closedir(entries)) != 0)
            ok = cleanup_error("closedir", current);
    }
    // These names still coordinate helpers surviving a core restart. Never unlink
    // an in-use lock inode or handback marker: leave general cleanup pending.
    int vpad = cleanup_lock(root, "vpad-probe.lock", current, 0);
    int usb = cleanup_lock(root, "ds5-usb.lock", current, 0);
    if (vpad == -2 || usb == -2)
        ok = 0;
    else {
        const char *locks[] = {"vpad-probe.lock", "ds5-usb.lock", "ds5-usb.handback"};
        for (size_t i = 0; i < sizeof locks / sizeof *locks; i++)
            if (!cleanup_unlink(locks[i], current))
                ok = 0;
    }
    if (vpad >= 0 && FS_CALL(close(vpad)) != 0)
        ok = cleanup_error("close vpad-probe.lock under", current);
    if (usb >= 0 && FS_CALL(close(usb)) != 0)
        ok = cleanup_error("close ds5-usb.lock under", current);
    if (!cleanup_external_tree(probe))
        ok = 0;
    int app = FS_CALL(open(assets, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    if (app < 0) {
        if (path_absent())
            cleanup_absent(assets, "");
        else {
            ok = cleanup_error("open", assets);
        }
    } else {
        // Keep ps5-discord.elf and the real /data/ps5-discord rollback snapshot.
        // A future release can retire both bridges together, after old updaters.
        const char *old[] = {"overlay.elf", "overlay-restart.elf", "overlay.build", "discord-capture.elf"};
        for (size_t i = 0; i < sizeof old / sizeof *old; i++)
            if (!cleanup_unlink(old[i], assets))
                ok = 0;
        if (FS_CALL(fsync(app)) != 0)
            ok = cleanup_error("fsync", assets);
        if (FS_CALL(close(app)) != 0)
            ok = cleanup_error("close", assets);
    }
    if (FS_CALL(fsync(root)) != 0)
        ok = cleanup_error("fsync", current);
    return ok && cleanup_mark(root, current, ".cleanup-v1");
}

static int cleanup_read(int dir, const char *where, const char *name, void *out, size_t size, int exact)
{
    char path[1024];
    if (!data_path(path, sizeof path, where, name)) return 0;
    int fd = FS_CALL(openat(dir, name, O_RDONLY | O_NONBLOCK | O_NOFOLLOW));
    if (fd < 0) {
        if (!path_absent()) cleanup_error("openat", path);
        return 0;
    }
    struct stat st;
    int ok = FS_CALL(fstat(fd, &st)) == 0;
    if (!ok) cleanup_error("fstat", path);
    else if (!S_ISREG(st.st_mode) || (exact && st.st_size != (off_t)size)) {
        errno = EINVAL;
        ok = cleanup_error("validate evidence", path);
    }
    size_t at = 0;
    while (ok && at < size) {
        ssize_t n = FS_CALL(read(fd, (char *)out + at, size - at));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            if (!n) errno = EIO;
            ok = cleanup_error("read", path);
        } else
            at += (size_t)n;
    }
    if (FS_CALL(close(fd)) != 0) ok = cleanup_error("close", path);
    return ok;
}

static int cleanup_new_overlay(int root, const char *current, const char *assets)
{
    // Prefixes of protocol.hpp Request/Status; validate both, the shared token,
    // a fresh monotonic heartbeat, and the build shipped in this app's assets.
    uint64_t request[3];
    struct { uint64_t signature, token, at_ms, updates; int32_t state; uint32_t attempts; } status;
    char build[17] = {0};
    char runtime_path[1024], worker_path[1024];
    if (!data_path(runtime_path, sizeof runtime_path, current, "overlay") ||
        !data_path(worker_path, sizeof worker_path, runtime_path, "worker.lock")) return 0;
    int runtime = FS_CALL(openat(root, "overlay", O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    if (runtime < 0 && !path_absent()) cleanup_error("openat", runtime_path);
    int app = FS_CALL(open(assets, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    if (app < 0 && !path_absent()) cleanup_error("open", assets);
    int ok = runtime >= 0 && app >= 0 && cleanup_read(runtime, runtime_path, "request.bin", request, sizeof request, 0) &&
             cleanup_read(runtime, runtime_path, "status.bin", &status, sizeof status, 0) &&
             cleanup_read(app, assets, "dcord-overlay.build", build, 16, 1);
    // A fresh file alone may belong to a worker that just exited. Require an
    // actual lock owner in the new runtime directory as well as matching status.
    int worker = ok ? FS_CALL(openat(runtime, "worker.lock", O_RDWR | O_NONBLOCK | O_NOFOLLOW)) : -1;
    if (ok && worker < 0 && !path_absent()) cleanup_error("openat", worker_path);
    struct stat lock_stat;
    ok = ok && worker >= 0;
    if (ok && FS_CALL(fstat(worker, &lock_stat)) != 0)
        ok = cleanup_error("fstat", worker_path);
    if (ok) ok = S_ISREG(lock_stat.st_mode);
    if (ok) {
        int acquired = FS_CALL(flock(worker, LOCK_EX | LOCK_NB));
        if (acquired != 0 && errno != EWOULDBLOCK) cleanup_error("flock", worker_path);
        ok = acquired != 0 && errno == EWOULDBLOCK;
    }
    if (worker >= 0 && FS_CALL(close(worker)) != 0) ok = cleanup_error("close", worker_path);
    if (runtime >= 0 && FS_CALL(close(runtime)) != 0) ok = cleanup_error("close", runtime_path);
    if (app >= 0 && FS_CALL(close(app)) != 0) ok = cleanup_error("close", assets);
    if (!ok)
        return 0;
    for (int i = 0; i < 16; i++)
        if (!isxdigit((unsigned char)build[i]))
            return 0;
    uint64_t bundled = strtoull(build, NULL, 16);
    const uint64_t magic = UINT64_C(0x31434f504c564f44);
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return 0;
    uint64_t ms = (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000;
    return bundled && request[0] == magic && request[1] == bundled && request[2] &&
           status.signature == magic && status.token == request[2] && status.state == 2 &&
           (status.at_ms > ms ? status.at_ms - ms <= 1000 : ms - status.at_ms < 3000);
}

static int cleanup_overlay(int root, const char *current, const char *legacy, const char *assets)
{
    struct stat st;
    if (FS_CALL(lstat(legacy, &st)) != 0) {
        if (path_absent()) {
            cleanup_absent(legacy, "");
            return cleanup_mark(root, current, ".cleanup-v1-overlay");
        }
        return cleanup_error("lstat", legacy);
    }
    if (!S_ISDIR(st.st_mode) || !cleanup_new_overlay(root, current, assets)) {
        log_info_printf("cleanup: new overlay build not confirmed or legacy path unsafe; leaving %s", legacy);
        return 0;
    }
    int dir = FS_CALL(open(legacy, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    if (dir < 0) {
        if (path_absent()) {
            cleanup_absent(legacy, "");
            return cleanup_mark(root, current, ".cleanup-v1-overlay");
        }
        return cleanup_error("open", legacy);
    }
    int parent = cleanup_lock(dir, "parent.lock", legacy, 1);
    int worker = cleanup_lock(dir, "worker.lock", legacy, 1);
    int ok = parent >= 0 && worker >= 0;
    if (ok) {
        char container[512];
        if (snprintf(container, sizeof container, "%s", legacy) >= (int)sizeof container)
            ok = 0;
        else {
            char *name = strrchr(container, '/');
            if (!name || name == container || !name[1])
                ok = 0;
            else {
                *name++ = 0;
                int base = FS_CALL(open(container, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
                if (base < 0) cleanup_error("open", container);
                ok = base >= 0 && cleanup_tree(base, name, container, 1, 0);
                if (base >= 0) {
                    if (ok && FS_CALL(fsync(base)) != 0)
                        ok = cleanup_error("fsync", container);
                    if (FS_CALL(close(base)) != 0)
                        ok = cleanup_error("close", container);
                }
            }
        }
    }
    if (parent >= 0 && FS_CALL(close(parent)) != 0)
        ok = cleanup_error("close parent.lock under", legacy);
    if (worker >= 0 && FS_CALL(close(worker)) != 0)
        ok = cleanup_error("close worker.lock under", legacy);
    if (FS_CALL(close(dir)) != 0)
        ok = cleanup_error("close", legacy);
    return ok && cleanup_mark(root, current, ".cleanup-v1-overlay");
}

int data_cleanup(const char *current, const char *legacy_probe, const char *legacy_overlay, const char *assets)
{
    int root = FS_CALL(open(current, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    if (root < 0) {
        cleanup_error("open", current);
        return 1;
    }
    int general = cleanup_marker(current, ".cleanup-v1");
    int overlay = cleanup_marker(current, ".cleanup-v1-overlay");
    // A visible marker may have survived a failed directory fsync in atomic_record;
    // sync the marker directory before accepting existing completion records.
    if ((general == 1 || overlay == 1) && FS_CALL(fsync(root)) != 0) {
        cleanup_error("fsync marker directory", current);
        if (general == 1) general = -1;
        if (overlay == 1) overlay = -1;
    }
    if (general < 0 || overlay < 0)
        log_info_printf("cleanup: invalid or unreadable completion marker; affected cleanup deferred");
    if (!general)
        general = cleanup_general(root, current, legacy_probe, assets);
    if (!overlay)
        overlay = cleanup_overlay(root, current, legacy_overlay, assets);
    int closed = FS_CALL(close(root)) == 0;
    if (!closed) cleanup_error("close", current);
    if (general != 1)
        log_info_printf("cleanup: general cleanup incomplete; retry on next start");
    if (overlay != 1)
        log_info_printf("cleanup: overlay cleanup incomplete; retry on next start");
    return closed && general == 1 && overlay == 1 ? 0 : 1;
}
