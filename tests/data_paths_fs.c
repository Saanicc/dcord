// SPDX-License-Identifier: AGPL-3.0-or-later
// Host-only filesystem faults. Production code has no test switches.
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int data_test_missing_eperm;
int data_test_missing_root_error;
int data_test_missing_guard_einval;
int data_test_missing_tv_einval;
unsigned data_test_missing_guard_hits;
unsigned data_test_missing_hits;
unsigned data_test_link_calls;
unsigned data_test_unsupported_at_calls;
unsigned data_test_missing_unlink_hits;
const char *data_test_fail_publish;
const char *data_test_fail_lstat;
const char *data_test_fail_mkdir;
const char *data_test_fail_unlink;
int data_test_fail_errno = EIO;
int data_test_leave_errno;
int data_test_fail_fsync_file;
int data_test_fail_fsync_dir;
int data_test_fail_fsync_dir_on_marker;
const char *data_test_marker_path;
unsigned data_test_fsync_file_hits;
unsigned data_test_fsync_dir_hits;

int __real_lstat(const char *, struct stat *);
int __real_mkdir(const char *, mode_t);
int __real_open(const char *, int, ...);
int __real_openat(int, const char *, int, ...);
int __real_unlink(const char *);
int __real_rmdir(const char *);
int __real_rename(const char *, const char *);
int __real_fsync(int);

static int unsupported_at(void)
{
    data_test_unsupported_at_calls++;
    if (!data_test_leave_errno) errno = 0; // PS5 stubs can leave errno untouched.
    return -1;
}

static int missing(int result)
{
    if (result < 0 && errno == ENOENT && data_test_missing_eperm) {
        errno = EPERM;
        data_test_missing_hits++;
    }
    return result;
}

int __wrap_link(const char *from, const char *to)
{
    (void)from;
    (void)to;
    data_test_link_calls++;
    errno = ENOENT;
    return -1;
}

int __wrap_linkat(int from, const char *name, int to, const char *target, int flags)
{
    (void)from;
    (void)name;
    (void)to;
    (void)target;
    (void)flags;
    data_test_link_calls++;
    return unsupported_at();
}

int __wrap_lstat(const char *path, struct stat *st)
{
    if (data_test_fail_lstat && !strcmp(path, data_test_fail_lstat)) {
        if (!data_test_leave_errno) errno = data_test_fail_errno;
        return -1;
    }
    int result = __real_lstat(path, st);
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    if (result < 0 && errno == ENOENT && data_test_missing_root_error &&
        (!strcmp(name, "old") || !strcmp(name, "new"))) {
        errno = data_test_missing_root_error == 1 ? EINVAL : 0;
        return -1;
    }
    if (result < 0 && errno == ENOENT && data_test_missing_guard_einval &&
        (!strcmp(name, "vpad-probe.lock") || !strcmp(name, "ds5-usb.lock"))) {
        errno = EINVAL;
        data_test_missing_guard_hits++;
        return -1;
    }
    if (result < 0 && errno == ENOENT && data_test_missing_tv_einval &&
        !strcmp(name, "tv-muted")) {
        errno = EINVAL;
        data_test_missing_hits++;
        return -1;
    }
    return missing(result);
}

int __wrap_fstatat(int dir, const char *name, struct stat *st, int flags)
{
    (void)dir; (void)name; (void)st; (void)flags;
    return unsupported_at();
}

int __wrap_mkdirat(int dir, const char *name, mode_t mode)
{
    (void)dir; (void)name; (void)mode;
    return unsupported_at();
}

int __wrap_fchmodat(int dir, const char *name, mode_t mode, int flags)
{
    (void)dir; (void)name; (void)mode; (void)flags;
    return unsupported_at();
}

int __wrap_symlinkat(const char *target, int dir, const char *name)
{
    (void)target; (void)dir; (void)name;
    return unsupported_at();
}

ssize_t __wrap_readlinkat(int dir, const char *name, char *out, size_t size)
{
    (void)dir; (void)name; (void)out; (void)size;
    return unsupported_at();
}

int __wrap_mkdir(const char *path, mode_t mode)
{
    if (data_test_fail_mkdir && !strcmp(path, data_test_fail_mkdir)) {
        if (!data_test_leave_errno) errno = data_test_fail_errno;
        return -1;
    }
    return __real_mkdir(path, mode);
}

int __wrap_open(const char *path, int flags, ...)
{
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list args;
        va_start(args, flags);
        mode = va_arg(args, mode_t);
        va_end(args);
    }
    return missing(__real_open(path, flags, mode));
}

int __wrap_openat(int dir, const char *path, int flags, ...)
{
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list args;
        va_start(args, flags);
        mode = va_arg(args, mode_t);
        va_end(args);
    }
    return missing(__real_openat(dir, path, flags, mode));
}

int __wrap_unlink(const char *path)
{
    if (data_test_fail_unlink && !strcmp(path, data_test_fail_unlink)) {
        if (!data_test_leave_errno) errno = data_test_fail_errno;
        return -1;
    }
    int result = __real_unlink(path);
    if (result < 0 && errno == ENOENT) {
        data_test_missing_unlink_hits++;
        errno = 0; // Missing optional files must be detected with lstat first.
    }
    return result;
}

int __wrap_unlinkat(int dir, const char *path, int flags)
{
    (void)dir; (void)path; (void)flags;
    return unsupported_at();
}

int __wrap_rmdir(const char *path)
{
    return missing(__real_rmdir(path));
}

int __wrap_renameat(int from, const char *name, int to, const char *target)
{
    (void)from; (void)name; (void)to; (void)target;
    return unsupported_at();
}

int __wrap_rename(const char *source, const char *target)
{
    const char *name = strrchr(source, '/');
    name = name ? name + 1 : source;
    if (data_test_fail_publish && !strcmp(name, ".rollback-copy-v1-stage") &&
        !strcmp(target, data_test_fail_publish)) {
        if (!data_test_leave_errno) errno = data_test_fail_errno;
        return -1;
    }
    return __real_rename(source, target);
}

int __wrap_fsync(int fd)
{
    struct stat st;
    int is_dir = fstat(fd, &st) == 0 && S_ISDIR(st.st_mode);
    if (is_dir) {
        data_test_fsync_dir_hits++;
        if (data_test_fail_fsync_dir) {
            if (!data_test_leave_errno) errno = data_test_fail_errno;
            return -1;
        }
        if (data_test_fail_fsync_dir_on_marker && data_test_marker_path) {
            struct stat mst;
            if (__real_lstat(data_test_marker_path, &mst) == 0) {
                if (!data_test_leave_errno) errno = data_test_fail_errno;
                return -1;
            }
        }
    } else {
        data_test_fsync_file_hits++;
        if (data_test_fail_fsync_file) {
            if (!data_test_leave_errno) errno = data_test_fail_errno;
            return -1;
        }
    }
    return __real_fsync(fd);
}
