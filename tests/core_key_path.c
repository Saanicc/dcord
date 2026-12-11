// SPDX-License-Identifier: AGPL-3.0-or-later
// Exercise the console keep path against a resolver seam, using only temporary files.
#include "app_path.h"
#include "core_key.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *install;
static int install_ok = 1, refreshed, zero_write, mode_error;
static const char *test_app_dir(void) { return install; }
static int test_app_resolved(void) { return install_ok; }
static int test_app_refresh(void) { ++refreshed; return 1; }
// The runtime mirror is outside this fixture: deny every /data operation.
static int runtime_path(const char *p) { return strncmp(p, "/data/", 6) == 0; }
static FILE *test_fopen(const char *p, const char *mode)
{
    if (runtime_path(p)) { errno = ENOENT; return NULL; }
    return fopen(p, mode);
}
static int test_open(const char *p, int flags, ...)
{
    if (runtime_path(p)) { errno = ENOENT; return -1; }
    va_list args;
    va_start(args, flags);
    int mode = flags & O_CREAT ? va_arg(args, int) : 0;
    va_end(args);
    return open(p, flags, mode);
}
static int test_mkdir(const char *p, mode_t mode)
{
    if (runtime_path(p)) { errno = ENOENT; return -1; }
    return mkdir(p, mode);
}
static int test_unlink(const char *p)
{
    if (runtime_path(p)) { errno = ENOENT; return -1; }
    return unlink(p);
}
static ssize_t test_write(int fd, const void *bytes, size_t n)
{
    return zero_write ? 0 : write(fd, bytes, n);
}
static int test_fchmod(int fd, mode_t mode)
{
    if (mode_error) { errno = mode_error; return -1; }
    return fchmod(fd, mode);
}
#define app_dir test_app_dir
#define app_path_resolved test_app_resolved
#define app_path_refresh test_app_refresh
#define fopen test_fopen
#define open test_open
#define mkdir test_mkdir
#define unlink test_unlink
#define write test_write
#define fchmod test_fchmod
#define __PROSPERO__ 1
#include "../src/core_key.c"
#undef __PROSPERO__
#undef app_dir
#undef app_path_resolved
#undef app_path_refresh
#undef fopen
#undef open
#undef mkdir
#undef unlink
#undef write
#undef fchmod

int main(void)
{
    char first[] = "/tmp/dcord-key-first-XXXXXX", second[] = "/tmp/dcord-key-second-XXXXXX";
    assert(mkdtemp(first) && mkdtemp(second));
    unsigned char raw[32] = {7};
    install = first;
    install_ok = 0;
    assert(core_key_make(install, raw) == -1 && errno == ENOENT);
    assert(!strcmp(core_key_error(), "install folder not found"));
    char absent[APP_PATH_CAP];
    snprintf(absent, sizeof absent, "%s/control.key", first);
    assert(access(absent, F_OK) == -1);
    install_ok = 1;
    assert(core_key_make(install, raw) == 0);
    char initial[CORE_KEY_LEN], after[CORE_KEY_LEN], file[APP_PATH_CAP];
    snprintf(file, sizeof file, "%s/control.key", first);
    FILE *f = fopen(file, "rb");
    assert(f && fread(initial, 1, sizeof initial, f) == sizeof initial);
    fclose(f);
    assert(unlink(file) == 0 && rmdir(first) == 0);
    install = second;
    core_key_keep(); // The resolver changed; no second core_key_make call.
    assert(refreshed == 1);
    snprintf(file, sizeof file, "%s/control.key", second);
    f = fopen(file, "rb");
    assert(f && fread(after, 1, sizeof after, f) == sizeof after);
    fclose(f);
    assert(!memcmp(initial, after, sizeof initial) && core_key_ok(after, sizeof after));
    assert(!*core_key_error());
    assert(unlink(file) == 0);
    const int unsupported[] = {EINVAL, EOPNOTSUPP, ENOSYS, EPERM};
    for (size_t i = 0; i < sizeof unsupported / sizeof *unsupported; ++i) {
        mode_error = unsupported[i];
        core_key_keep();
        assert(!*core_key_error() && access(file, F_OK) == 0);
        assert(unlink(file) == 0);
    }
    mode_error = EIO;
    core_key_keep();
    assert(strstr(core_key_error(), strerror(EIO)) && access(file, F_OK) == -1);
    mode_error = 0;
    zero_write = 1;
    core_key_keep();
    assert(errno == EIO && strstr(core_key_error(), strerror(EIO)));
    zero_write = 0;
    core_key_keep();
    assert(!*core_key_error());
    assert(unlink(file) == 0 && mkdir(file, 0700) == 0);
    core_key_keep(); // Rename onto a directory fails; mirror's ENOENT must not replace it.
    assert(errno == EISDIR);
    install_ok = 0;
    assert(strstr(core_key_error(), "cannot write ") && strstr(core_key_error(), "/control.key:"));
    assert(strstr(core_key_error(), strerror(EISDIR)));
    assert(core_key_ok(initial, sizeof initial));
    assert(rmdir(file) == 0);
    core_key_keep();
    assert(!strcmp(core_key_error(), "install folder not found"));
    assert(access(file, F_OK) == -1); // Unresolved folder must not receive a replacement key.
    install_ok = 1;
    core_key_keep();
    assert(!*core_key_error());
    assert(unlink(file) == 0 && rmdir(second) == 0);
}
