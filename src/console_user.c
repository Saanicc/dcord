// SPDX-License-Identifier: AGPL-3.0-or-later
#include "console_user.h"

#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define USER_LIMIT 64
#define NAME_LIMIT 64
#define DUMMY_RECHECK_SECONDS 5

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int32_t dummy_uid = -1, last_real = -1, effective = -1;
static uint32_t generation;
static time_t dummy_checked;

#ifdef __PROSPERO__
#include <dlfcn.h>

int sceUserServiceInitialize(void *);
int sceUserServiceGetForegroundUser(int32_t *);
int sceUserServiceGetUserName(int32_t, char *, size_t);

static pthread_once_t user_once = PTHREAD_ONCE_INIT;
static void *user_lib;

static void user_init(void)
{
    sceUserServiceInitialize(NULL); // Already initialized is fine; core owns no termination.
    user_lib = dlopen("libSceUserService.sprx", RTLD_LAZY);
}

static int32_t raw_user(void)
{
    pthread_once(&user_once, user_init);
    int32_t uid = -1;
    return sceUserServiceGetForegroundUser(&uid) == 0 && uid >= 0 ? uid : -1;
}

static int user_name(int32_t uid, char *name, size_t size)
{
    pthread_once(&user_once, user_init);
    memset(name, 0, size);
    int rc = sceUserServiceGetUserName(uid, name, size);
    // An unterminated/truncated result cannot be an exact match.
    return rc == 0 && memchr(name, 0, size) != NULL;
}

static int user_list(int32_t *ids)
{
    pthread_once(&user_once, user_init);
    int (*list)(int32_t *) = user_lib ?
        (int (*)(int32_t *))dlsym(user_lib, "sceUserServiceGetRegisteredUserIdList") : NULL;
    memset(ids, 0xff, USER_LIMIT * sizeof *ids);
    return list && list(ids) == 0;
}

static time_t user_time(void) { return time(NULL); }
#else
#include "console_user_test.h"

static int32_t fake_foreground = -1;
static time_t fake_time;
static struct {
    int present, lookup_ok;
    int32_t uid;
    char name[NAME_LIMIT];
} fake_users[USER_LIMIT];

static int32_t raw_user(void) { return fake_foreground >= 0 ? fake_foreground : -1; }
static time_t user_time(void) { return fake_time; }

static int user_name(int32_t uid, char *name, size_t size)
{
    for (int i = 0; i < USER_LIMIT; ++i)
        if (fake_users[i].present && fake_users[i].uid == uid) {
            if (!fake_users[i].lookup_ok) return 0;
            snprintf(name, size, "%s", fake_users[i].name);
            return 1;
        }
    return 0;
}

static int user_list(int32_t *ids)
{
    for (int i = 0; i < USER_LIMIT; ++i)
        ids[i] = fake_users[i].present ? fake_users[i].uid : -1;
    return 1;
}

void console_user_test_reset(void)
{
    pthread_mutex_lock(&lock);
    memset(fake_users, 0, sizeof fake_users);
    fake_foreground = dummy_uid = last_real = effective = -1;
    generation = 0;
    fake_time = dummy_checked = 0;
    pthread_mutex_unlock(&lock);
}

void console_user_test_foreground(int32_t uid)
{
    pthread_mutex_lock(&lock);
    fake_foreground = uid;
    pthread_mutex_unlock(&lock);
}

void console_user_test_name(int32_t uid, const char *name, int lookup_ok)
{
    pthread_mutex_lock(&lock);
    int slot = -1;
    for (int i = 0; i < USER_LIMIT; ++i) {
        if (fake_users[i].present && fake_users[i].uid == uid) { slot = i; break; }
        if (!fake_users[i].present && slot < 0) slot = i;
    }
    if (slot >= 0) {
        fake_users[slot].present = 1;
        fake_users[slot].uid = uid;
        fake_users[slot].lookup_ok = lookup_ok;
        snprintf(fake_users[slot].name, sizeof fake_users[slot].name, "%s", name ? name : "");
    }
    pthread_mutex_unlock(&lock);
}

void console_user_test_advance(unsigned seconds)
{
    pthread_mutex_lock(&lock);
    fake_time += seconds;
    pthread_mutex_unlock(&lock);
}
#endif

// Called only with lock held. A failed recheck invalidates the old classification.
static void recheck_dummy(int force)
{
    time_t now = user_time();
    if (dummy_uid < 0 || (!force && now >= dummy_checked &&
                         now - dummy_checked < DUMMY_RECHECK_SECONDS)) return;
    char name[NAME_LIMIT];
    if (!user_name(dummy_uid, name, sizeof name) || strcmp(name, CONSOLE_DUMMY_NAME) != 0)
        dummy_uid = -1;
    dummy_checked = now;
}

static int is_dummy(int32_t uid, int *named)
{
    *named = 0;
    if (uid < 0) return 0;
    recheck_dummy(uid != dummy_uid);
    if (uid == dummy_uid) { *named = 1; return 1; }
    char name[NAME_LIMIT];
    if (!user_name(uid, name, sizeof name)) return 0;
    *named = 1;
    if (strcmp(name, CONSOLE_DUMMY_NAME) != 0) return 0;
    dummy_uid = uid;
    dummy_checked = user_time();
    return 1;
}

static int32_t resolve(void)
{
    int32_t raw = raw_user(), next = -1;
    int named;
    if (raw >= 0) {
        if (is_dummy(raw, &named)) {
            // A user whose name lookup previously failed must not become its own fallback.
            if (last_real == raw) last_real = -1;
            next = last_real;
        } else {
            next = raw;
            if (named) last_real = raw;
        }
    }
    if (next != effective) { effective = next; ++generation; }
    return next;
}

int32_t console_foreground_raw(void)
{
    pthread_mutex_lock(&lock);
    int32_t uid = raw_user();
    pthread_mutex_unlock(&lock);
    return uid;
}

int32_t console_effective_user(void)
{
    pthread_mutex_lock(&lock);
    int32_t uid = resolve();
    pthread_mutex_unlock(&lock);
    return uid;
}

uint32_t console_identity_generation(void)
{
    pthread_mutex_lock(&lock);
    uint32_t value = generation;
    pthread_mutex_unlock(&lock);
    return value;
}

int console_is_dummy(int32_t uid)
{
    pthread_mutex_lock(&lock);
    int named;
    int result = is_dummy(uid, &named);
    pthread_mutex_unlock(&lock);
    return result;
}

int32_t console_dummy_user(void)
{
    pthread_mutex_lock(&lock);
    recheck_dummy(0);
    if (dummy_uid < 0) {
        int32_t ids[USER_LIMIT];
        if (user_list(ids))
            for (int i = 0; i < USER_LIMIT; ++i) {
                int named;
                if (ids[i] >= 0 && is_dummy(ids[i], &named)) break;
            }
    }
    int32_t uid = dummy_uid;
    pthread_mutex_unlock(&lock);
    return uid;
}
