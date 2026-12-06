// SPDX-License-Identifier: AGPL-3.0-or-later
// No devices: migration and log I/O stay inside a temporary directory.
#include <fcntl.h>
#include <stdarg.h>
#include <unistd.h>
static int log_test_open(const char *path, int flags, ...);
static ssize_t log_test_write(int fd, const void *data, size_t size);
#define open log_test_open
#define write log_test_write
#include "../src/log.c" // exercise the bounded writer without flooding stderr
#undef open
#undef write
#include "../src/data_paths.h"

#include <assert.h>
#include <dirent.h>
#include <stdint.h>
#include <sys/file.h>

static int fail_log_open;
static pthread_mutex_t sink_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t sink_wake = PTHREAD_COND_INITIALIZER;
static int stall_write, sink_entered;
static int log_test_open(const char *path, int flags, ...)
{
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    if (fail_log_open && strstr(path, "/core.log")) {
        fail_log_open = 0;
        errno = EIO;
        return -1;
    }
    return open(path, flags, mode);
}
static ssize_t log_test_write(int fd, const void *data, size_t size)
{
    pthread_mutex_lock(&sink_lock);
    while (stall_write) {
        sink_entered = 1;
        pthread_cond_broadcast(&sink_wake);
        pthread_cond_wait(&sink_wake, &sink_lock);
    }
    pthread_mutex_unlock(&sink_lock);
    return write(fd, data, size);
}

extern int data_test_leave_errno;
extern int data_test_missing_eperm;
extern int data_test_missing_root_error;
extern int data_test_missing_guard_einval;
extern int data_test_missing_tv_einval;
extern unsigned data_test_missing_guard_hits;
extern unsigned data_test_missing_hits, data_test_link_calls;
extern const char *data_test_fail_publish;
extern const char *data_test_fail_lstat, *data_test_fail_mkdir;
extern const char *data_test_fail_unlink;
extern int data_test_fail_errno;
extern int data_test_fail_fsync_file;
extern int data_test_fail_fsync_dir;
extern int data_test_fail_fsync_dir_on_marker;
extern const char *data_test_marker_path;
extern unsigned data_test_fsync_file_hits;
extern unsigned data_test_fsync_dir_hits;
extern unsigned data_test_unsupported_at_calls;
extern unsigned data_test_missing_unlink_hits;

static int publish_error_logged;
static int stalled_audit_logged;
static const char *unknown_call, *unknown_path;
static int unknown_error_logged;
void status_log(const char *line)
{
    if (strstr(line, "rollback rename .rollback-copy-v1-stage to") && strstr(line, "errno 5"))
        publish_error_logged = 1;
    if (strstr(line, "INFO stalled sink audit"))
        stalled_audit_logged = 1;
    if (unknown_call && unknown_path && strstr(line, unknown_call) &&
        strstr(line, unknown_path) && strstr(line, "errno unknown"))
        unknown_error_logged = 1;
}

static void put(const char *directory, const char *name, const char *text)
{
    char path[600];
    snprintf(path, sizeof path, "%s/%s", directory, name);
    FILE *f = fopen(path, "w");
    assert(f && fputs(text, f) >= 0 && fclose(f) == 0);
}

static off_t bytes(const char *path)
{
    struct stat st;
    assert(stat(path, &st) == 0);
    return st.st_size;
}

static void remove_all(const char *path)
{
    struct stat st;
    assert(lstat(path, &st) == 0);
    if (!S_ISDIR(st.st_mode)) {
        assert(unlink(path) == 0);
        return;
    }
    DIR *d = opendir(path);
    assert(d);
    for (struct dirent *e; (e = readdir(d));) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        char child[800];
        snprintf(child, sizeof child, "%s/%s", path, e->d_name);
        remove_all(child);
    }
    closedir(d);
    assert(rmdir(path) == 0);
}

static int present(const char *dir, const char *name);
static void same_text(const char *dir, const char *name, const char *expected);

static mode_t permissions(const char *dir, const char *name)
{
    char path[600];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    struct stat st;
    assert(stat(path, &st) == 0);
    return st.st_mode & 0777;
}

static void recovery(const char *root)
{
    char old[400], current[400];
    snprintf(old, sizeof old, "%s/recover-old", root);
    snprintf(current, sizeof current, "%s/recover-new", root);
    assert(!mkdir(old, 0700));
    put(old, "token", "legacy session");put(old, "token-1234", "user session");
    put(old, "prefs", "old prefs");put(old, "prefs-1234", "old user prefs");
    put(old, "unrelated", "do not copy");
    put(old, "remoteplay-1234.bin", "pairing");
    char bonds[600];
    snprintf(bonds, sizeof bonds, "%s/bt", old);
    assert(!mkdir(bonds, 0700));
    put(bonds, "bonds", "headset keys");
    data_test_fail_lstat = old;data_test_fail_errno = EIO;
    int flags = data_prepare(old, current);
    data_test_fail_lstat = NULL;
    assert((flags & DATA_FAILED) && !data_rollback_ready(flags));
    data_recover(old, current);
    same_text(current, "token", "legacy session");same_text(current, "token-1234", "user session");
    same_text(current, "prefs", "old prefs");same_text(current, "prefs-1234", "old user prefs");
    assert(!present(current, "unrelated"));
    same_text(current, "remoteplay-1234.bin", "pairing"); // Remote Play pairing and BT bonds too
    char new_bonds[600];
    snprintf(new_bonds, sizeof new_bonds, "%s/bt", current);
    same_text(new_bonds, "bonds", "headset keys");
    put(current, "token", "new session");put(current, "prefs", "new prefs");
    data_recover(old, current);
    same_text(current, "token", "new session");same_text(current, "prefs", "new prefs");
    same_text(old, "token", "legacy session");
    // Once a user claimed the shared sign-in, recovery must not bring it back for another user.
    char claimed[600];
    snprintf(claimed, sizeof claimed, "%s/token", current);
    assert(!unlink(claimed));put(current, ".legacy-token-owner", "token-1234");
    data_recover(old, current);
    assert(!present(current, "token"));
    remove_all(current);put(root, "recover-new", "blocked path");
    assert(data_prepare(old, current) & DATA_FAILED);
    data_recover(old, current);
    same_text(root, "recover-new", "blocked path");
    assert(!unlink(current));remove_all(old);
}

static void migration(const char *root)
{
    char old[400], current[400], path[600], bonds[512], nested[600];
    snprintf(old, sizeof old, "%s/old", root);
    snprintf(current, sizeof current, "%s/new", root);
    assert(mkdir(old, 0700) == 0);
    put(old, "token-1234", "private");
    put(old, "token", "legacy token");
    put(old, "prefs-1234", "preferences");
    put(old, "prefs", "legacy prefs");
    snprintf(path, sizeof path, "%s/token-1234", old);
    assert(chmod(path, 0644) == 0); // copied tokens must still become owner-only
    snprintf(path, sizeof path, "%s/prefs-1234", old);
    assert(chmod(path, 0640) == 0);
    const char *kept[] = {"remoteplay-1234.bin", "remoteplay-1234.txt", "remoteplay-use", "update-bad"};
    for (size_t i = 0; i < sizeof kept / sizeof *kept; i++)
        put(old, kept[i], "important");
    const char *excluded[] = {"capture.log", "core.log", "capture.lock", "capture.conn", "voice_session",
                              "vpad-probe.lock", "ds5-usb.lock", "remoteplay-1234.json", "remoteplay.bin", "remoteplay.txt"};
    for (size_t i = 0; i < sizeof excluded / sizeof *excluded; i++)
        put(old, excluded[i], "must not copy");
    snprintf(path, sizeof path, "%s/logs", old);
    assert(mkdir(path, 0700) == 0);
    put(path, "app.log", "must not copy");
    snprintf(bonds, sizeof bonds, "%s/bt", old);
    assert(mkdir(bonds, 0750) == 0);
    put(bonds, "bond-1234.key", "bond key");
    put(bonds, "bond-1234.name", "headset");
    put(bonds, "on", "1");
    put(bonds, "last", "1234");
    snprintf(path, sizeof path, "%s/bond-1234.key", bonds);
    assert(chmod(path, 0600) == 0);
    snprintf(path, sizeof path, "%s/bond-1234.name", bonds);
    assert(chmod(path, 0640) == 0);
    snprintf(nested, sizeof nested, "%s/nested", bonds);
    assert(mkdir(nested, 0700) == 0);
    put(nested, "state", "whole BT tree");
    struct stat before, after, legacy;
    assert(stat(old, &before) == 0);
    assert(data_prepare(old, current) == (DATA_MIGRATED | DATA_COPIED));
    assert(stat(current, &after) == 0 && before.st_ino == after.st_ino);
    assert(lstat(old, &legacy) == 0 && S_ISDIR(legacy.st_mode) && legacy.st_ino != after.st_ino);
    assert((legacy.st_mode & 0777) == 0700);
    assert(present(current, ".rollback-copy-v1"));
    same_text(old, "token-1234", "private");
    same_text(old, "token", "legacy token");
    same_text(old, "prefs", "legacy prefs");
    assert(permissions(old, "token-1234") == 0600 && permissions(old, "token") == 0600);
    assert(permissions(current, "token-1234") == 0644); // source modes/data untouched
    assert(permissions(old, "prefs-1234") == 0640);
    assert(permissions(old, "bt") == permissions(current, "bt"));
    assert(permissions(bonds, "bond-1234.key") == 0600 && permissions(bonds, "bond-1234.name") == 0640);
    same_text(bonds, "bond-1234.key", "bond key");
    same_text(bonds, "bond-1234.name", "headset");
    same_text(bonds, "on", "1");
    same_text(bonds, "last", "1234");
    same_text(nested, "state", "whole BT tree");
    for (size_t i = 0; i < sizeof kept / sizeof *kept; i++)
        same_text(old, kept[i], "important");
    for (size_t i = 0; i < sizeof excluded / sizeof *excluded; i++) {
        assert(!present(old, excluded[i]));
        assert(present(current, excluded[i]));
    }
    assert(!present(old, "logs") && !present(old, ".rollback-copy-v1"));
    // A rolled-back writer sees a real directory and can save a new sign-in.
    put(old, "token-1234", "rollback sign-in");
    assert(data_prepare(old, current) == DATA_BOTH_EXIST);
    same_text(old, "token-1234", "rollback sign-in");
    same_text(current, "token-1234", "private");
    put(current, "token-1234", "new primary sign-in");
    assert(data_prepare(old, current) == DATA_BOTH_EXIST); // snapshot is never refreshed
    same_text(old, "token-1234", "rollback sign-in");
    remove_all(old);
    assert(data_prepare(old, current) == 0 && !present(root, "old")); // one-time marker respected
    remove_all(current);

    // Upgrade a dev-build symlink, keeping the canonical directory and its contents.
    assert(mkdir(current, 0700) == 0);
    put(current, "token", "dev sign-in");
    assert(symlink(current, old) == 0);
    assert(data_prepare(old, current) == DATA_COPIED);
    assert(lstat(old, &legacy) == 0 && S_ISDIR(legacy.st_mode));
    same_text(old, "token", "dev sign-in");
    assert(permissions(old, "token") == 0600);
    remove_all(old);
    remove_all(current);

    // Both real directories predate this migration: no merge, overwrite or marker.
    assert(mkdir(old, 0750) == 0 && mkdir(current, 0700) == 0);
    put(old, "token", "old version wrote here");
    put(current, "token", "prefer canonical");
    assert(stat(old, &before) == 0);
    assert(data_prepare(old, current) == DATA_BOTH_EXIST);
    assert(stat(old, &after) == 0 && before.st_ino == after.st_ino && before.st_mode == after.st_mode);
    same_text(old, "token", "old version wrote here");
    same_text(current, "token", "prefer canonical");
    assert(!present(current, ".rollback-copy-v1"));
    remove_all(old);
    remove_all(current);

    // An interrupted attempt is private staging, never a partial live old directory.
    assert(mkdir(current, 0700) == 0);
    put(current, "token", "complete sign-in");
    put(current, "prefs", "complete preferences");
    snprintf(path, sizeof path, "%s/.rollback-copy-v1-stage", current);
    assert(mkdir(path, 0700) == 0);
    struct stat stage_before, stage_after, bt_before, bt_after;
    assert(stat(path, &stage_before) == 0);
    put(path, "token", "partial");
    put(path, "capture.log", "stale excluded staging file");
    snprintf(bonds, sizeof bonds, "%s/.rollback-copy-v1-stage/bt", current);
    assert(mkdir(bonds, 0700) == 0);
    put(bonds, "partial.key", "partial bond");
    assert(chmod(bonds, 0500) == 0); // interrupted stage may already have preserved read-only modes
    assert(stat(bonds, &bt_before) == 0);
    snprintf(nested, sizeof nested, "%s/bt", current);
    assert(mkdir(nested, 0700) == 0);
    put(nested, "complete.key", "complete bond");
    snprintf(path, sizeof path, "%s/prefs-unsafe", current);
    assert(symlink("/missing-private-source", path) == 0);
    int flags = data_prepare(old, current);
    assert((flags & DATA_COPY_FAILED) && !(flags & DATA_FAILED));
    assert(!present(current, ".rollback-copy-v1") && !present(root, "old"));
    same_text(current, "token", "complete sign-in");
    assert(unlink(path) == 0);
    // Publication failure leaves the complete stage and receipt ready for retry.
    publish_error_logged = 0;
    data_test_fail_publish = old;
    assert(data_prepare(old, current) == DATA_COPY_FAILED);
    assert(publish_error_logged);
    assert(present(current, ".rollback-copy-v1-pending"));
    assert(!present(current, ".rollback-copy-v1") && !present(root, "old"));
    snprintf(path, sizeof path, "%s/.rollback-copy-v1-stage", current);
    assert(stat(path, &stage_after) == 0 && stage_after.st_ino == stage_before.st_ino);
    same_text(path, "token", "complete sign-in");
    same_text(path, "prefs", "complete preferences");
    data_test_fail_publish = NULL;
    assert(data_prepare(old, current) == DATA_COPIED);
    assert(stat(old, &stage_after) == 0 && stage_after.st_ino == stage_before.st_ino);
    snprintf(bonds, sizeof bonds, "%s/bt", old);
    assert(stat(bonds, &bt_after) == 0 && bt_after.st_ino == bt_before.st_ino);
    same_text(bonds, "complete.key", "complete bond");
    assert(!present(bonds, "partial.key"));
    same_text(old, "token", "complete sign-in");
    same_text(old, "prefs", "complete preferences");
    assert(!present(old, "capture.log") && present(old, "bt") && !present(current, ".rollback-copy-v1-stage"));

    // Simulate a crash after publishing the complete directory but before its marker.
    // An inode receipt can finish only our publication; never rewrite rollback writes.
    snprintf(path, sizeof path, "%s/.rollback-copy-v1", current);
    assert(unlink(path) == 0 && stat(old, &legacy) == 0);
    char receipt[128];
    snprintf(receipt, sizeof receipt, "%ju %ju\n", (uintmax_t)legacy.st_dev, (uintmax_t)legacy.st_ino);
    put(current, ".rollback-copy-v1-pending", receipt);
    put(old, "token", "signed in after publication");
    assert(data_prepare(old, current) == (DATA_BOTH_EXIST | DATA_COPIED));
    same_text(old, "token", "signed in after publication");
    assert(present(current, ".rollback-copy-v1") && !present(current, ".rollback-copy-v1-pending"));
    remove_all(old);
    remove_all(current);
    // Fresh install: an empty real rollback directory, not a symlink.
    assert(data_prepare(old, current) == DATA_COPIED);
    assert(lstat(old, &legacy) == 0 && S_ISDIR(legacy.st_mode));
    remove_all(old);
    remove_all(current);

    // R11-25 (option B): migration with failed snapshot publication continues with current,
    // reports rollback not ready, retries on later starts, and unlocks once complete.
    assert(mkdir(old, 0700) == 0);
    put(old, "token", "migrated-secret");
    data_test_fail_publish = old;
    int migrated_flags = data_prepare(old, current);
    assert(migrated_flags == (DATA_MIGRATED | DATA_COPY_FAILED) && !data_rollback_ready(migrated_flags));
    same_text(current, "token", "migrated-secret");
    assert(!present(root, "old") && !present(current, ".rollback-copy-v1"));
    int retry_flags = data_prepare(old, current);
    assert(retry_flags == DATA_COPY_FAILED && !data_rollback_ready(retry_flags));
    data_test_fail_publish = NULL;
    retry_flags = data_prepare(old, current);
    assert(retry_flags == DATA_COPIED && data_rollback_ready(retry_flags));
    same_text(old, "token", "migrated-secret");
    assert(present(current, ".rollback-copy-v1"));
    remove_all(old);
    remove_all(current);

    // A stray non-directory blocking the legacy path is left untouched and keeps rollback gated.
    assert(mkdir(current, 0700) == 0);
    put(current, "token", "stray-check");
    put(root, "old", "stray file");
    int stray_flags = data_prepare(old, current);
    assert(stray_flags == (DATA_BOTH_EXIST | DATA_COPY_FAILED) && !data_rollback_ready(stray_flags));
    same_text(root, "old", "stray file");
    assert(!present(current, ".rollback-copy-v1"));
    assert(unlink(old) == 0);
    stray_flags = data_prepare(old, current);
    assert(stray_flags == DATA_COPIED && data_rollback_ready(stray_flags));
    same_text(old, "token", "stray-check");
    assert(present(current, ".rollback-copy-v1"));
    remove_all(old);
    remove_all(current);
}

static void unknown_errors(const char *root)
{
    char old[400], current[400], path[600], probe[400], overlay[400], assets[400];
    snprintf(old, sizeof old, "%s/unknown-old", root);
    snprintf(current, sizeof current, "%s/unknown-new", root);
    snprintf(probe, sizeof probe, "%s/unknown-probe", root);
    snprintf(overlay, sizeof overlay, "%s/unknown-overlay", root);
    snprintf(assets, sizeof assets, "%s/unknown-assets", root);
    assert(mkdir(current, 0700) == 0 && mkdir(assets, 0700) == 0);
    put(current, "token", "keep primary sign-in");
    data_test_fail_errno = 0;
    unknown_path = path;

    // Unknown marker lookup failure must defer, even with stale ENOENT.
    snprintf(path, sizeof path, "%s/.rollback-copy-v1", current);
    data_test_fail_lstat = path;
    unknown_call = "lstat marker";
    unknown_error_logged = 0;
    errno = ENOENT;
    assert(data_prepare(old, current) == DATA_COPY_FAILED && unknown_error_logged);
    data_test_fail_lstat = NULL;
    assert(!present(root, "unknown-old") && !present(current, ".rollback-copy-v1"));

    // Unknown mkdir failure must not be mistaken for EEXIST or publish anything.
    snprintf(path, sizeof path, "%s/.rollback-copy-v1-stage", current);
    data_test_fail_mkdir = path;
    unknown_call = "mkdir stage";
    unknown_error_logged = 0;
    errno = EEXIST;
    assert(data_prepare(old, current) == DATA_COPY_FAILED && unknown_error_logged);
    data_test_fail_mkdir = NULL;
    assert(!present(root, "unknown-old") && !present(current, ".rollback-copy-v1-stage"));

    // Failed rename retains stage/receipt; retry publishes once, then stays idempotent.
    data_test_fail_publish = old;
    unknown_path = old;
    unknown_call = "rename .rollback-copy-v1-stage to";
    unknown_error_logged = 0;
    assert(data_prepare(old, current) == DATA_COPY_FAILED && unknown_error_logged);
    data_test_fail_publish = NULL;
    assert(present(current, ".rollback-copy-v1-pending") && !present(current, ".rollback-copy-v1"));
    assert(!present(root, "unknown-old"));
    assert(data_prepare(old, current) == DATA_COPIED);
    assert(data_prepare(old, current) == DATA_BOTH_EXIST);
    same_text(old, "token", "keep primary sign-in");

    snprintf(path, sizeof path, "%s/.cleanup-v1", current);
    data_test_fail_lstat = path;
    unknown_path = path;
    unknown_call = "lstat marker";
    unknown_error_logged = 0;
    assert(data_cleanup(current, probe, overlay, assets) == 1 && unknown_error_logged);
    data_test_fail_lstat = NULL;
    assert(!present(current, ".cleanup-v1"));
    // Existing temp with an unknown unlink error must defer, never masquerade as absent.
    put(current, ".cleanup-v1.tmp", "interrupted marker");
    snprintf(path, sizeof path, "%s/.cleanup-v1.tmp", current);
    data_test_fail_unlink = path;
    unknown_call = "unlink record temporary file";
    unknown_error_logged = 0;
    assert(data_cleanup(current, probe, overlay, assets) == 1 && unknown_error_logged);
    data_test_fail_unlink = NULL;
    assert(present(current, ".cleanup-v1.tmp") && !present(current, ".cleanup-v1"));
    assert(data_cleanup(current, probe, overlay, assets) == 0);
    assert(data_cleanup(current, probe, overlay, assets) == 0);
    same_text(current, "token", "keep primary sign-in");

    // Logger mkdir uses the same strict return-value check, never stale EEXIST.
    snprintf(path, sizeof path, "%s/unknown-logs", root);
    data_test_fail_mkdir = path;
    errno = EEXIST;
    assert(log_init(path, NULL) == -1);
    data_test_fail_mkdir = NULL;
    assert(!present(root, "unknown-logs"));

    unknown_call = unknown_path = NULL;
    data_test_fail_errno = EIO;
    remove_all(old);
    remove_all(current);
    remove_all(assets);
}

static void *write_lines(void *unused)
{
    (void)unused;
    for (int i = 0; i < 500; i++)
        file_line("concurrent log line");
    return NULL;
}

static void rotation(const char *root)
{
    char directory[400], active[512], previous[512];
    snprintf(directory, sizeof directory, "%s/logs", root);
    snprintf(active, sizeof active, "%s/core.log", directory);
    snprintf(previous, sizeof previous, "%s/core.prev.log", directory);
    assert(log_init(directory, NULL) == 0);
    // Exactly full stays intact until the next line; one backup, bounded active file.
    assert(ftruncate(file_fd, LOG_FILE_LIMIT) == 0);
    file_line("after rotation");
    assert(bytes(previous) == LOG_FILE_LIMIT);
    assert(bytes(active) == (off_t)strlen("[discord] after rotation\n"));
    assert(ftruncate(file_fd, LOG_FILE_LIMIT - 1) == 0);
    file_line("next rotation");
    assert(bytes(previous) == LOG_FILE_LIMIT - 1 && bytes(active) < LOG_FILE_LIMIT);
    // Try-lock avoids waiting behind another writer.
    assert(pthread_mutex_lock(&file_lock) == 0);
    off_t was = bytes(active);
    file_line("must skip a busy sink");
    assert(bytes(active) == was);
    assert(pthread_mutex_unlock(&file_lock) == 0);
    // LOG callers never wait behind a stalled background writer either.
    assert(pthread_mutex_lock(&queue_lock) == 0);
    queue_line("must skip a busy queue");
    assert(queue_count == 0);
    int saved_wait = log_info_wait_ms;
    log_info_wait_ms = 40;
    int64_t start = log_mono_ms();
    log_info_printf("busy queue audit");
    assert(log_mono_ms() - start < 500 && bytes(active) == was);
    assert(pthread_mutex_unlock(&queue_lock) == 0);
    log_info_printf("cleanup test audit");
    log_flush(1000);
    assert(bytes(active) > was);
    FILE *audit = fopen(active, "r");
    const char *entry = "[discord] INFO cleanup test audit\n";
    char audit_line[100];
    assert(audit && fseek(audit, -(long)strlen(entry), SEEK_END) == 0);
    assert(fgets(audit_line, sizeof audit_line, audit) && !strcmp(audit_line, entry));
    fclose(audit);
    // A stalled write never runs on the audit caller, and queue memory stays fixed.
    alarm(5);
    pthread_mutex_lock(&sink_lock);
    stall_write = 1;
    pthread_mutex_unlock(&sink_lock);
    log_info_printf("stall writer here");
    pthread_mutex_lock(&sink_lock);
    while (!sink_entered) pthread_cond_wait(&sink_wake, &sink_lock);
    pthread_mutex_unlock(&sink_lock);
    start = log_mono_ms();
    stalled_audit_logged = 0;
    log_info_printf("stalled sink audit");
    assert(log_mono_ms() - start < 500 && stalled_audit_logged);
    log_info_wait_ms = 0;
    for (int i = 0; i < 100; i++) log_info_printf("bounded audit %d", i);
    pthread_mutex_lock(&queue_lock);
    assert(audit_count == 64);
    pthread_mutex_unlock(&queue_lock);
    pthread_mutex_lock(&sink_lock);
    stall_write = 0;
    pthread_cond_broadcast(&sink_wake);
    pthread_mutex_unlock(&sink_lock);
    log_flush(1000);
    alarm(0);
    log_info_wait_ms = saved_wait;
    // Failed reopen after rotation is retried on the following line.
    assert(ftruncate(file_fd, LOG_FILE_LIMIT) == 0);
    fail_log_open = 1;
    file_line("failed rotation reopen");
    assert(file_fd == -1 && !fail_log_open);
    file_line("recovered logging");
    assert(file_fd >= 0 && bytes(active) == (off_t)strlen("[discord] recovered logging\n"));
    // R1-11: log_flush drains queued LOG lines to core.log within its timeout.
    {
        LOG("flush-test-marker-r1-11");
        log_flush(1000);
        FILE *fl = fopen(active, "r");
        assert(fl);
        char buf[512];
        int found = 0;
        while (fgets(buf, sizeof buf, fl))
            if (strstr(buf, "flush-test-marker-r1-11"))
                found = 1;
        fclose(fl);
        assert(found);
    }
    pthread_t threads[4];
    for (int i = 0; i < 4; i++)
        assert(pthread_create(&threads[i], NULL, write_lines, NULL) == 0);
    for (int i = 0; i < 4; i++)
        assert(pthread_join(threads[i], NULL) == 0);
    assert(bytes(active) <= LOG_FILE_LIMIT);
    log_flush(1000);
}

static void app_copy(const char *root)
{
    char source[512], destination[512], missing[512];
    snprintf(source, sizeof source, "%s/source.log", root);
    snprintf(destination, sizeof destination, "%s/logs/app.log", root);
    snprintf(missing, sizeof missing, "%s/missing.log", root);
    FILE *f = fopen(source, "w");
    assert(f);
    for (int i = 0; i < LOG_FILE_LIMIT + 123; i++)
        assert(fputc(i % 251, f) != EOF);
    assert(fclose(f) == 0);
    assert(log_copy_tail(source, destination) == 0 && bytes(destination) == LOG_FILE_LIMIT);
    f = fopen(destination, "r");
    assert(f);
    for (int i = 123; i < LOG_FILE_LIMIT + 123; i++)
        assert(fgetc(f) == i % 251);
    assert(fgetc(f) == EOF && fclose(f) == 0);
    assert(log_copy_tail(missing, destination) == -1 && bytes(destination) == LOG_FILE_LIMIT);
    put(root, "source.log", "short log");
    assert(log_copy_tail(source, destination) == 0 && bytes(destination) == 9);
    put(root, "app.log", "current app");
    put(root, "app.prev.log", "previous app");
    snprintf(app_dir, sizeof app_dir, "%s", root);
    copy_app_logs();
    assert(bytes(destination) == 11);
    snprintf(destination, sizeof destination, "%s/logs/app.prev.log", root);
    assert(bytes(destination) == 12);
    // Same size but changed mtime still refreshes; unchanged files do not replace output.
    struct stat first, unchanged;
    assert(stat(destination, &first) == 0);
    copy_app_logs();
    assert(stat(destination, &unchanged) == 0 && first.st_ino == unchanged.st_ino);
    put(root, "app.prev.log", "updated logs");
    struct timespec times[2] = {{first.st_mtim.tv_sec + 2, 0}, {first.st_mtim.tv_sec + 2, 0}};
    snprintf(source, sizeof source, "%s/app.prev.log", root);
    assert(utimensat(AT_FDCWD, source, times, 0) == 0);
    copy_app_logs();
    assert(stat(destination, &unchanged) == 0 && first.st_ino != unchanged.st_ino);
}

static int present(const char *dir, const char *name)
{
    char path[600];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    struct stat st;
    return lstat(path, &st) == 0;
}

static void same_text(const char *dir, const char *name, const char *expected)
{
    char path[600], text[200] = {0};
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "r");
    assert(f);
    size_t n = fread(text, 1, sizeof text - 1, f);
    assert(!ferror(f) && n == strlen(expected) && !strcmp(text, expected));
    fclose(f);
}

static void blob(const char *dir, const char *name, const void *data, size_t size)
{
    char path[600];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "w");
    assert(f && fwrite(data, 1, size, f) == size && fclose(f) == 0);
}

static void overlay_evidence(const char *data, const char *assets, uint64_t build, int stale)
{
    const uint64_t magic = UINT64_C(0x31434f504c564f44);
    uint64_t request[] = {magic, build, 123};
    struct timespec now;
    assert(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    struct { uint64_t signature, token, at_ms, updates; int32_t state; uint32_t attempts; } status = {
        magic, 123, (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000, 4, 2, 1};
    if (stale)
        status.at_ms = status.at_ms >= 10000 ? status.at_ms - 10000 : UINT64_MAX;
    char runtime[512];
    snprintf(runtime, sizeof runtime, "%s/overlay", data);
    assert(mkdir(runtime, 0700) == 0 || errno == EEXIST);
    blob(runtime, "request.bin", request, sizeof request);
    blob(runtime, "status.bin", &status, sizeof status);
    put(assets, "dcord-overlay.build", "0123456789abcdef");
}

static void protected_data(const char *data, const char *assets)
{
    const char *keep[] = {"token-1234", "prefs-1234", "voice_session", "update-bad",
                          "capture.lock", "capture.conn", "remoteplay-1234.bin", "ds5-usb.taken"};
    for (size_t i = 0; i < sizeof keep / sizeof *keep; i++)
        same_text(data, keep[i], "keep private");
    char bonds[512];
    snprintf(bonds, sizeof bonds, "%s/bt", data);
    same_text(bonds, "bond", "keep private");
    same_text(assets, "ps5-discord.elf", "compatibility core");
    same_text(assets, "dcord.elf", "new core");
    same_text(assets, "control.key", "keep app");
    same_text(assets, "eboot.bin", "keep app");
}

static void cleanup(const char *root)
{
    char data[400], assets[400], probe[400], legacy[400], logs[512], path[600];
    snprintf(data, sizeof data, "%s/cleanup-data", root);
    snprintf(assets, sizeof assets, "%s/assets", root);
    snprintf(probe, sizeof probe, "%s/old-probe", root);
    snprintf(legacy, sizeof legacy, "%s/old-overlay", root);
    assert(mkdir(data, 0700) == 0 && mkdir(assets, 0700) == 0);
    snprintf(logs, sizeof logs, "%s/logs", data);
    assert(mkdir(logs, 0700) == 0);
    const char *keep[] = {"token-1234", "prefs-1234", "voice_session", "update-bad",
                          "capture.lock", "capture.conn", "remoteplay-1234.bin", "ds5-usb.taken"};
    for (size_t i = 0; i < sizeof keep / sizeof *keep; i++)
        put(data, keep[i], "keep private");
    snprintf(path, sizeof path, "%s/bt", data);
    assert(mkdir(path, 0700) == 0);
    put(path, "bond", "keep private");
    put(assets, "ps5-discord.elf", "compatibility core");
    put(assets, "dcord.elf", "new core");
    put(assets, "control.key", "keep app");
    put(assets, "eboot.bin", "keep app");
    snprintf(path, sizeof path, "%s/compat", root);
    assert(mkdir(path, 0700) == 0);
    put(path, "token", "rollback sign-in");
    const char *remove[] = {"vpad-probe.log", "vpad-usb-call.log", "usb-audio-probe.log", "usb-audio-probe.wav",
                            "controller-audio.log", "vpad-probe.lock", "ds5-usb.lock", "ds5-usb.handback"};
    for (size_t i = 0; i < sizeof remove / sizeof *remove; i++)
        put(data, remove[i], "old");
    const char *old_assets[] = {"overlay.elf", "overlay-restart.elf", "overlay.build", "discord-capture.elf"};
    for (size_t i = 0; i < sizeof old_assets / sizeof *old_assets; i++)
        put(assets, old_assets[i], "old");
    put(data, "capture.log", "old capture");
    put(data, "capture.log.prev", "old previous capture");
    put(logs, "capture.log", "new capture wins");
    assert(mkdir(probe, 0700) == 0 && mkdir(legacy, 0700) == 0);
    put(probe, "probe.log", "old probe");
    // Recursive deletion must unlink symlinks rather than follow them into private data.
    snprintf(path, sizeof path, "%s/private-link", probe);
    assert(symlink(data, path) == 0);
    put(legacy, "worker.log", "old overlay");
    put(legacy, "parent.lock", "");
    put(legacy, "worker.lock", "");
    // First run without build evidence: finish only general cleanup.
    assert(data_cleanup(data, probe, legacy, assets) == 1);
    assert(present(data, ".cleanup-v1") && !present(data, ".cleanup-v1-overlay"));
    same_text(logs, "capture.log", "new capture wins");
    same_text(logs, "capture.prev.log", "old previous capture");
    assert(!present(data, "capture.log") && !present(data, "capture.log.prev"));
    for (size_t i = 0; i < sizeof remove / sizeof *remove; i++)
        assert(!present(data, remove[i]));
    for (size_t i = 0; i < sizeof old_assets / sizeof *old_assets; i++)
        assert(!present(assets, old_assets[i]));
    assert(!present(root, "old-probe") && present(root, "old-overlay"));
    protected_data(data, assets);
    // General marker is run-once: even newly recreated obsolete files are left alone.
    put(data, "vpad-probe.log", "after cleanup");
    put(assets, "overlay.elf", "after cleanup");
    overlay_evidence(data, assets, UINT64_C(0x0123456789abcdef), 0);
    assert(data_cleanup(data, probe, legacy, assets) == 1); // fresh files, no live worker
    assert(!present(data, ".cleanup-v1-overlay"));
    overlay_evidence(data, assets, UINT64_C(0x1111111111111111), 0);
    snprintf(path, sizeof path, "%s/overlay/worker.lock", data);
    int live_worker = open(path, O_CREAT | O_RDWR, 0600);
    assert(live_worker >= 0 && flock(live_worker, LOCK_EX | LOCK_NB) == 0);
    assert(data_cleanup(data, probe, legacy, assets) == 1); // wrong running build
    assert(present(data, "vpad-probe.log") && present(assets, "overlay.elf"));
    overlay_evidence(data, assets, UINT64_C(0x0123456789abcdef), 1);
    assert(data_cleanup(data, probe, legacy, assets) == 1); // stale status is not proof
    for (int which = 0; which < 2; which++) {
        overlay_evidence(data, assets, UINT64_C(0x0123456789abcdef), 0);
        snprintf(path, sizeof path, "%s/%s", legacy, which ? "worker.lock" : "parent.lock");
        int held = open(path, O_RDWR);
        assert(held >= 0 && flock(held, LOCK_EX | LOCK_NB) == 0);
        assert(data_cleanup(data, probe, legacy, assets) == 1);
        assert(present(legacy, "worker.log") && !present(data, ".cleanup-v1-overlay"));
        close(held);
    }
    // An interruption may have removed the lock files before removing the tree.
    snprintf(path, sizeof path, "%s/parent.lock", legacy);
    assert(unlink(path) == 0);
    snprintf(path, sizeof path, "%s/worker.lock", legacy);
    assert(unlink(path) == 0);
    overlay_evidence(data, assets, UINT64_C(0x0123456789abcdef), 0);
    assert(data_cleanup(data, probe, legacy, assets) == 0);
    assert(!present(root, "old-overlay") && present(data, ".cleanup-v1-overlay"));
    assert(mkdir(legacy, 0700) == 0);
    put(legacy, "after-marker", "keep after marker");
    assert(data_cleanup(data, probe, legacy, assets) == 0);
    assert(present(legacy, "after-marker"));
    protected_data(data, assets);
    // Simulate interrupted cleanup with both log names present and no general
    // marker. The existing destination wins without requiring hard links.
    snprintf(path, sizeof path, "%s/.cleanup-v1", data);
    assert(unlink(path) == 0);
    put(data, "capture.log.prev", "partially moved");
    snprintf(path, sizeof path, "%s/capture.log.prev", data);
    put(logs, "capture.prev.log", "destination survives");
    put(data, "usb-audio-probe.log", "still pending");
    // A locked current helper also keeps general cleanup pending and keeps the lock inode.
    put(data, "vpad-probe.lock", "");
    put(data, "ds5-usb.lock", "");
    put(data, "ds5-usb.handback", "pending marker");
    snprintf(path, sizeof path, "%s/vpad-probe.lock", data);
    int held = open(path, O_RDWR);
    assert(held >= 0 && flock(held, LOCK_EX | LOCK_NB) == 0);
    assert(data_cleanup(data, probe, legacy, assets) == 1);
    assert(!present(data, ".cleanup-v1") && present(data, "vpad-probe.lock") && present(data, "ds5-usb.handback"));
    close(held);
    snprintf(path, sizeof path, "%s/ds5-usb.lock", data);
    held = open(path, O_RDWR);
    assert(held >= 0 && flock(held, LOCK_EX | LOCK_NB) == 0);
    assert(data_cleanup(data, probe, legacy, assets) == 1);
    assert(present(data, "ds5-usb.lock") && present(data, "ds5-usb.handback"));
    close(held);
    assert(data_cleanup(data, probe, legacy, assets) == 0);
    same_text(logs, "capture.prev.log", "destination survives");
    assert(!present(data, "capture.log.prev") && !present(data, "usb-audio-probe.log"));
    assert(!present(data, "vpad-probe.log") && !present(data, "ds5-usb.handback"));
    protected_data(data, assets);
    // The real rollback snapshot remains intact; cleanup never handles its path.
    snprintf(path, sizeof path, "%s/compat", root);
    struct stat st;
    assert(lstat(path, &st) == 0 && S_ISDIR(st.st_mode));
    same_text(path, "token", "rollback sign-in");
    remove_all(path);
    // Missing overlay tree: finish its marker even without a running overlay.
    snprintf(path, sizeof path, "%s/.cleanup-v1-overlay", data);
    assert(unlink(path) == 0);
    remove_all(legacy);
    assert(data_cleanup(data, probe, legacy, assets) == 0);
    // Existing non-regular destination never authorizes deleting the legacy log.
    snprintf(path, sizeof path, "%s/.cleanup-v1", data);
    assert(unlink(path) == 0);
    snprintf(path, sizeof path, "%s/capture.log", logs);
    assert(unlink(path) == 0 && mkdir(path, 0700) == 0);
    put(data, "capture.log", "only recoverable log");
    assert(data_cleanup(data, probe, legacy, assets) == 1 && present(data, "capture.log"));
    assert(rmdir(path) == 0);
    assert(data_cleanup(data, probe, legacy, assets) == 0);
    // EPERM from unlink of an existing file is denial, even on PS5.
    snprintf(path, sizeof path, "%s/.cleanup-v1", data);
    assert(unlink(path) == 0);
    put(data, "usb-audio-probe.log", "denied");
    snprintf(path, sizeof path, "%s/usb-audio-probe.log", data);
    data_test_fail_unlink = path;
    data_test_fail_errno = EPERM;
    assert(data_cleanup(data, probe, legacy, assets) == 1 && !present(data, ".cleanup-v1"));
    assert(present(data, "usb-audio-probe.log"));
    data_test_fail_unlink = NULL;
    data_test_fail_errno = EIO;
    assert(data_cleanup(data, probe, legacy, assets) == 0);
    // An actual failed unlink leaves the marker absent, so the next run can finish.
    snprintf(path, sizeof path, "%s/.cleanup-v1", data);
    assert(unlink(path) == 0);
    snprintf(path, sizeof path, "%s/usb-audio-probe.wav", data);
    assert(mkdir(path, 0700) == 0);
    assert(data_cleanup(data, probe, legacy, assets) == 1 && !present(data, ".cleanup-v1"));
    assert(rmdir(path) == 0);
    assert(data_cleanup(data, probe, legacy, assets) == 0);
    // EINVAL is absence only from the lookup of a missing guard, never a type failure.
    snprintf(path, sizeof path, "%s/.cleanup-v1", data);
    assert(unlink(path) == 0);
    snprintf(path, sizeof path, "%s/vpad-probe.lock", data);
    assert(mkdir(path, 0700) == 0);
    assert(data_cleanup(data, probe, legacy, assets) == 1 && !present(data, ".cleanup-v1"));
    assert(present(data, "vpad-probe.lock"));
    assert(rmdir(path) == 0);
    assert(data_cleanup(data, probe, legacy, assets) == 0);
    // R11-21: a visible cleanup marker left after a failed directory fsync must resync
    // the directory on retry instead of returning 0 while directory fsync still fails.
    {
        char marker[600];
        snprintf(marker, sizeof marker, "%s/.cleanup-v1", data);
        assert(unlink(marker) == 0);
        data_test_marker_path = marker;
        data_test_fail_fsync_dir_on_marker = 1;
        assert(data_cleanup(data, probe, legacy, assets) == 1);
        assert(present(data, ".cleanup-v1")); // renamed in place, but dir fsync failed
        // While dir fsync still fails, existing marker must NOT be accepted as durable.
        assert(data_cleanup(data, probe, legacy, assets) == 1);
        data_test_fail_fsync_dir_on_marker = 0;
        data_test_marker_path = NULL;
        data_test_fsync_dir_hits = 0;
        assert(data_cleanup(data, probe, legacy, assets) == 0);
        assert(data_test_fsync_dir_hits > 0);
    }
    protected_data(data, assets);
    close(live_worker);
    remove_all(data);
    remove_all(assets);
}

static void tv_marker(const char *directory)
{
    char path[600];
    snprintf(path, sizeof path, "%s/tv-muted", directory);
    assert(data_tv_muted(directory, -1) == 0);
    assert(data_tv_muted(directory, 0) == 0); // existence check avoids missing unlink
    assert(data_tv_muted(directory, 1) == 1);
    assert(present(directory, "tv-muted"));
    assert(data_tv_muted(directory, 1) == 1); // idempotent
    data_test_fail_unlink = path;
    assert(data_tv_muted(directory, 0) == -1);
    assert(data_tv_muted(directory, -1) == 1);
    data_test_fail_unlink = NULL;
    assert(data_tv_muted(directory, 0) == 0);
    assert(data_tv_muted(directory, -1) == 0);
    data_test_fail_lstat = path;
    assert(data_tv_muted(directory, -1) == -1);
    assert(data_tv_muted(directory, 1) == -1);
    data_test_fail_lstat = NULL;
    assert(mkdir(path, 0700) == 0);
    assert(data_tv_muted(directory, -1) == -1); // refuse non-regular markers
    assert(data_tv_muted(directory, 1) == -1);
    assert(rmdir(path) == 0);
    // R11-19: failed file/dir fsync must not be bypassed by marker presence on retry.
    data_test_fail_fsync_file = 1;
    assert(data_tv_muted(directory, 1) == -1);
    assert(present(directory, "tv-muted")); // file created, file fsync failed
    assert(data_tv_muted(directory, 1) == -1); // retry must still resync and fail
    data_test_fail_fsync_file = 0;
    data_test_fail_fsync_dir = 1;
    assert(data_tv_muted(directory, 1) == -1); // containing directory fsync must succeed
    data_test_fail_fsync_dir = 0;
    data_test_fsync_file_hits = 0;
    data_test_fsync_dir_hits = 0;
    assert(data_tv_muted(directory, 1) == 1);
    assert(data_test_fsync_file_hits > 0 && data_test_fsync_dir_hits > 0);
    assert(data_tv_muted(directory, 0) == 0);
}

static void token_owner_and_copy_limits(const char *root)
{
    char current[400], old[400], path[600];
    snprintf(current, sizeof current, "%s/token-current", root);
    snprintf(old, sizeof old, "%s/token-old", root);
    assert(mkdir(current, 0700) == 0);
    put(current, "token", "legacy sign-in");
    assert(data_prepare(old, current) == DATA_COPIED);
    assert(data_token_migrate(current, "token-00000001") == 0);
    data_token_forget_legacy(current, old, "token-00000002");
    same_text(old, "token", "legacy sign-in");
    put(old, "token-00000002", "other user");
    data_token_forget_legacy(current, old, "token-00000001");
    assert(!present(old, "token"));
    same_text(old, "token-00000002", "other user");
    // A receipt from a failed rename cannot claim a still-unmigrated token.
    put(current, "token", "unclaimed");
    put(old, "token", "unclaimed rollback");
    data_token_forget_legacy(current, old, "token-00000001");
    same_text(old, "token", "unclaimed rollback");
    remove_all(old); remove_all(current);

    assert(mkdir(current, 0700) == 0);
    const char *names[] = {"token-00000001", "token-00000002"};
    for (int i = 0; i < 2; i++) {
        snprintf(path, sizeof path, "%s/%s", current, names[i]);
        int fd = open(path, O_CREAT | O_WRONLY, 0600);
        assert(fd >= 0 && ftruncate(fd, 9 * 1024 * 1024) == 0 && close(fd) == 0);
    }
    assert(data_prepare(old, current) & DATA_COPY_FAILED);
    assert(!present(root, "token-old") && !present(current, ".rollback-copy-v1"));
    for (int i = 0; i < 2; i++) put(current, names[i], "small");
    assert(data_prepare(old, current) == DATA_COPIED);
    remove_all(old); remove_all(current);
    assert(mkdir(current, 0700) == 0);
    for (int i = 0; i < 4097; i++) {
        char name[32];
        snprintf(name, sizeof name, "ignored-%u", (unsigned)i);
        put(current, name, "");
    }
    assert(data_prepare(old, current) & DATA_COPY_FAILED);
    assert(!present(root, "token-old") && !present(current, ".rollback-copy-v1"));
    remove_all(current);
}

int main(void)
{
    char directory[] = "/tmp/dcord-data-logs-XXXXXX";
    assert(mkdtemp(directory));
    // Prove both hard-link seams are active; migration/cleanup must never call them.
    assert(link("unused", "unused") == -1 && errno == ENOENT);
    assert(linkat(AT_FDCWD, "unused", AT_FDCWD, "unused", 0) == -1 && errno == 0);
    char missing[600];
    snprintf(missing, sizeof missing, "%s/missing-unlink", directory);
    assert(unlink(missing) == -1 && errno == 0);
    data_test_missing_unlink_hits = 0;
    data_test_link_calls = 0;
    data_test_unsupported_at_calls = 0;
    token_owner_and_copy_limits(directory);
    tv_marker(directory);
    recovery(directory);
    migration(directory);
    data_test_missing_root_error = 1;migration(directory);
    data_test_missing_root_error = 2;migration(directory);
    data_test_missing_root_error = 0;
    unknown_errors(directory);
    data_test_leave_errno = 1;
    unknown_errors(directory);
    data_test_leave_errno = 0;
    rotation(directory);
    app_copy(directory);
    cleanup(directory);
    assert(data_test_link_calls == 0 && data_test_unsupported_at_calls == 0 && data_test_missing_unlink_hits == 0);
    // Repeat all migration/cleanup scenarios with the PS5 missing-path behavior.
    data_test_missing_eperm = 1;
    tv_marker(directory);
    migration(directory);
    unknown_errors(directory);
    cleanup(directory);
    assert(data_test_missing_hits > 0 && data_test_link_calls == 0 && data_test_unsupported_at_calls == 0 && data_test_missing_unlink_hits == 0);
    data_test_missing_eperm = 0;
    data_test_missing_tv_einval = 1;
    tv_marker(directory); // missing probe/create/remove: EINVAL is absence, existing markers still work
    data_test_missing_tv_einval = 0;
    data_test_missing_guard_einval = 1;
    cleanup(directory);
    assert(data_test_missing_guard_hits > 0);
    assert(data_test_unsupported_at_calls == 0 && data_test_missing_unlink_hits == 0);
    data_test_missing_guard_einval = 0;
    log_flush(2000);
    remove_all(directory);
    puts("data/logs: migration, real rollback snapshot, rotation, contention, app tail cap/refresh, versioned cleanup, live-lock guards, unsupported *at avoidance, unknown errno retry and missing-path EPERM passed");
    return 0;
}
