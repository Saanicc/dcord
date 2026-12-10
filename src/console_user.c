// SPDX-License-Identifier: AGPL-3.0-or-later
#include "console_user.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define USER_LIMIT 64
#define NAME_LIMIT 64
#define DUMMY_RECHECK_SECONDS 5

// Poll serialization never blocks snapshot readers across UserService IPC.
static pthread_mutex_t poll_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int32_t dummy_uid = -1, last_real = -1, effective = -1;
static int32_t sampled_raw = -1, sampled_dummy = -1, previous_raw = -1;
static uint32_t generation;
static struct { int32_t uid; int known, dummy; } classifications[USER_LIMIT];
static time_t dummy_checked;
static int32_t saved_uid = -1; // the id last written to saved_path
#ifdef __PROSPERO__
static char saved_path[1024] = "/data/dcord/last-real-user";
#else
static char saved_path[1024]; // Host fakes persist only with an explicit test path.
#endif

#ifdef __PROSPERO__
#include <dlfcn.h>

int sceUserServiceInitialize(void *);
int sceUserServiceGetForegroundUser(int32_t *);
int sceUserServiceGetUserName(int32_t, char *, size_t);

static pthread_once_t user_once = PTHREAD_ONCE_INIT;
static void *user_lib;
static int (*registered_users)(int32_t *);

static void user_init(void)
{
    sceUserServiceInitialize(NULL); // Already initialized is fine; core owns no termination.
    user_lib = dlopen("libSceUserService.sprx", RTLD_LAZY);
    registered_users = user_lib ? (int (*)(int32_t *))
        dlsym(user_lib, "sceUserServiceGetRegisteredUserIdList") : NULL;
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
    memset(ids, 0xff, USER_LIMIT * sizeof *ids);
    return registered_users && registered_users(ids) == 0;
}

static time_t user_time(void) { return time(NULL); }
#else
#include "console_user_test.h"

static int32_t fake_foreground = -1;
static time_t fake_time;
static unsigned fake_name_calls, fake_raw_calls;
static struct {
    int present, lookup_ok;
    int32_t uid;
    char name[NAME_LIMIT];
} fake_users[USER_LIMIT];

static int32_t raw_user(void) { ++fake_raw_calls; return fake_foreground >= 0 ? fake_foreground : -1; }
static time_t user_time(void) { return fake_time; }

static int user_name(int32_t uid, char *name, size_t size)
{
    ++fake_name_calls;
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
    pthread_mutex_lock(&poll_lock);
    pthread_mutex_lock(&lock);
    memset(fake_users, 0, sizeof fake_users);
    fake_foreground = dummy_uid = last_real = effective = -1;
    sampled_raw = sampled_dummy = previous_raw = -1;
    memset(classifications, 0, sizeof classifications);
    fake_name_calls = fake_raw_calls = 0;
    generation = 0;
    saved_uid = -1;
    saved_path[0] = 0;
    fake_time = dummy_checked = 0;
    pthread_mutex_unlock(&lock);
    pthread_mutex_unlock(&poll_lock);
}

void console_user_test_path(const char *path)
{
    pthread_mutex_lock(&poll_lock);
    snprintf(saved_path, sizeof saved_path, "%s", path ? path : "");
    pthread_mutex_unlock(&poll_lock);
}

void console_user_test_foreground(int32_t uid)
{
    pthread_mutex_lock(&poll_lock);
    fake_foreground = uid;
    pthread_mutex_unlock(&poll_lock);
}

void console_user_test_name(int32_t uid, const char *name, int lookup_ok)
{
    pthread_mutex_lock(&poll_lock);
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
    pthread_mutex_unlock(&poll_lock);
}

void console_user_test_advance(unsigned seconds)
{
    pthread_mutex_lock(&poll_lock);
    fake_time += seconds;
    pthread_mutex_unlock(&poll_lock);
}
void console_user_test_calls(unsigned *raw, unsigned *names)
{
    pthread_mutex_lock(&poll_lock);
    *raw = fake_raw_calls;
    *names = fake_name_calls;
    pthread_mutex_unlock(&poll_lock);
}
#endif

// Poll-only classification cache. Failed names remain unclassified, but cannot keep
// a previous real user's identity alive after a new raw user has been observed.
static int classify(int32_t uid, int retry)
{
    if (uid < 0) return 0;
    int slot = -1, cached = 0;
    for (int i = 0; i < USER_LIMIT; ++i) {
        if (classifications[i].known && classifications[i].uid == uid) {
            slot = i;
            cached = classifications[i].dummy;
            if (retry != 1) return cached;
            break;
        }
        if (!classifications[i].known && slot < 0) slot = i;
    }
    if (!retry) return cached;
    char name[NAME_LIMIT];
    if (!user_name(uid, name, sizeof name)) return cached;
    int dummy = strcmp(name, CONSOLE_DUMMY_NAME) == 0;
    if (slot >= 0) {
        classifications[slot].uid = uid;
        classifications[slot].known = 1;
        classifications[slot].dummy = dummy;
    }
    if (dummy) { dummy_uid = uid; dummy_checked = user_time(); }
    else if (dummy_uid == uid) dummy_uid = -1;
    return dummy;
}

// The poll lock covers persistence too; snapshot readers never wait for file I/O.
// 1 when uid is on disk; a failure is retried on the next poll.
static int save_real(int32_t uid)
{
    if (!saved_path[0] || uid <= 0) return 0;
    char name[NAME_LIMIT];
    if (!user_name(uid, name, sizeof name) || strcmp(name, CONSOLE_DUMMY_NAME) == 0) return 0;
    char tmp[sizeof saved_path + 5];
    snprintf(tmp, sizeof tmp, "%s.tmp", saved_path);
    FILE *f = fopen(tmp, "w");
    if (!f) return 0;
    int ok = fprintf(f, "%ld\n", (long)uid) > 0;
    if (fclose(f) != 0) ok = 0;
    if (ok && rename(tmp, saved_path) == 0) return 1;
    remove(tmp);
    return 0;
}

static int32_t load_real(void)
{
    if (!saved_path[0]) return -1;
    FILE *f = fopen(saved_path, "r");
    if (!f) return -1;
    char text[64], *end;
    int ok = fgets(text, sizeof text, f) != NULL;
    fclose(f);
    if (!ok) return -1;
    errno = 0;
    long uid = strtol(text, &end, 10);
    if (errno || end == text || uid <= 0 || uid > INT32_MAX) return -1;
    while (isspace((unsigned char)*end)) ++end;
    if (*end) return -1;
    int32_t ids[USER_LIMIT];
    if (!user_list(ids)) return -1;
    for (int i = 0; i < USER_LIMIT; ++i) {
        if (ids[i] != uid) continue;
        char name[NAME_LIMIT];
        if (user_name((int32_t)uid, name, sizeof name) && strcmp(name, CONSOLE_DUMMY_NAME) != 0)
            return (int32_t)uid;
        break;
    }
    return -1;
}

void console_user_poll(void)
{
    pthread_mutex_lock(&poll_lock);
    int32_t raw = raw_user();
    time_t now = user_time();
    int due = now < dummy_checked || now - dummy_checked >= DUMMY_RECHECK_SECONDS;
    if (dummy_uid >= 0 && due) {
        char name[NAME_LIMIT];
        // Only a successful contrary result invalidates an established dummy.
        if (user_name(dummy_uid, name, sizeof name) && strcmp(name, CONSOLE_DUMMY_NAME) != 0) {
            for (int i = 0; i < USER_LIMIT; ++i)
                if (classifications[i].known && classifications[i].uid == dummy_uid)
                    classifications[i].dummy = 0;
            dummy_uid = -1;
        }
        dummy_checked = now;
    }
    int dummy = raw == dummy_uid && raw >= 0;
    if (!dummy) dummy = classify(raw, raw != previous_raw);
    // Discover the managed user on the poller too: no reader ever performs IPC.
    if (dummy_uid < 0 && (previous_raw == -1 || due)) {
        int32_t ids[USER_LIMIT];
        if (user_list(ids))
            for (int i = 0; i < USER_LIMIT; ++i)
                if (ids[i] != 0 && ids[i] != -1 && classify(ids[i], 2)) break;
        dummy_checked = now;
        dummy = raw >= 0 && raw == dummy_uid;
    }
    // Until a real user is known (also after a failed first query), the dummy uses the saved one.
    if (dummy && last_real < 0)
        last_real = load_real();
    int32_t next = -1;
    if (raw >= 0) {
        if (dummy) {
            if (last_real == raw) last_real = -1;
            next = last_real;
        } else {
            next = last_real = raw;
        }
    }
    if (!dummy && last_real >= 0 && last_real != saved_uid && save_real(last_real))
        saved_uid = last_real;
    previous_raw = raw;
    pthread_mutex_lock(&lock);
    sampled_raw = raw;
    sampled_dummy = dummy_uid;
    if (next != effective) { effective = next; ++generation; }
    pthread_mutex_unlock(&lock);
    pthread_mutex_unlock(&poll_lock);
}

int32_t console_foreground_raw(void)
{
    pthread_mutex_lock(&lock);
    int32_t uid = sampled_raw;
    pthread_mutex_unlock(&lock);
    return uid;
}

void console_effective_snapshot(int32_t *user, uint32_t *identity)
{
    pthread_mutex_lock(&lock);
    *user = effective;
    *identity = generation;
    pthread_mutex_unlock(&lock);
}

int32_t console_effective_user(void)
{
    int32_t uid;
    uint32_t identity;
    console_effective_snapshot(&uid, &identity);
    return uid;
}

uint32_t console_identity_generation(void)
{
    int32_t uid;
    uint32_t identity;
    console_effective_snapshot(&uid, &identity);
    return identity;
}

int console_is_dummy(int32_t uid)
{
    pthread_mutex_lock(&lock);
    int result = uid >= 0 && uid == sampled_dummy;
    pthread_mutex_unlock(&lock);
    return result;
}

int32_t console_dummy_user(void)
{
    pthread_mutex_lock(&lock);
    int32_t uid = sampled_dummy;
    pthread_mutex_unlock(&lock);
    return uid;
}
