// SPDX-License-Identifier: GPL-3.0-or-later
// Probe: can a payload bring another local user to the front? Launches the Dcord app with the
// "dcord-live-dummy" user id (sceSystemServiceLaunchApp's context, as in
// app/tools/controllers/launch.c, from shsrv's launch_app), watches the foreground user, then
// tries again after sceUserServiceLogin, then launches Dcord for the original user to return.
// Only launches our own title. Log: /data/dcord/logs/user-switch-probe.log and the kernel log.
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <ps5/klog.h>

#define TITLE "PPSA99072"
#define DUMMY "dcord-live-dummy"
#define LOG_PATH "/data/dcord/logs/user-switch-probe.log"

typedef struct {
    uint32_t size, user_id, options;
    uint64_t crash_report;
    uint32_t flags;
} launch_context_t;

int sceUserServiceInitialize(void *);
int sceUserServiceGetForegroundUser(int32_t *);
int sceUserServiceGetRegisteredUserIdList(int32_t *);
int sceUserServiceGetLoginUserIdList(int32_t *);
int sceUserServiceGetUserName(int32_t, char *, size_t);
int sceUserServiceLogin(int32_t);
void sceUserServiceTerminate(void);
int sceSystemServiceLaunchApp(const char *, char **, launch_context_t *);
int sceKernelSetProcessName(const char *);

static FILE *out;

static void say(const char *fmt, ...)
{
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    klog_printf("user-switch-probe: %s\n", line);
    if (out) { fprintf(out, "%ld %s\n", (long)time(NULL), line); fflush(out); }
}

static int32_t foreground(void)
{
    int32_t user = -1;
    int rc = sceUserServiceGetForegroundUser(&user);
    return rc == 0 ? user : -1;
}

static void list_users(const char *what, int (*get)(int32_t *))
{
    int32_t ids[64]; // the system writes more than 16 entries (core uses 64)
    memset(ids, 0xff, sizeof ids);
    int rc = get(ids);
    char line[200] = "";
    for (int i = 0; i < 64; i++)
        if (ids[i] != -1 && ids[i] != 0) {
            size_t n = strlen(line);
            snprintf(line + n, sizeof line - n, " %08x", (unsigned)ids[i]);
        }
    say("%s rc=0x%08x:%s", what, (unsigned)rc, line);
}

static int32_t find_dummy(void)
{
    int32_t ids[64]; // the system writes more than 16 entries (core uses 64)
    memset(ids, 0xff, sizeof ids);
    if (sceUserServiceGetRegisteredUserIdList(ids) != 0) return -1;
    for (int i = 0; i < 64; i++) {
        char name[32] = "";
        if (ids[i] == -1 || ids[i] == 0) continue;
        if (sceUserServiceGetUserName(ids[i], name, sizeof name) == 0 && !strcmp(name, DUMMY))
            return ids[i];
    }
    return -1;
}

static int launch_as(int32_t user)
{
    launch_context_t context = {0};
    char *args[] = {0};
    context.user_id = (uint32_t)user;
    return sceSystemServiceLaunchApp(TITLE, args, &context);
}

// Foreground user once a second for seconds; 1 if it became want.
static int watch(int32_t want, int seconds)
{
    int32_t last = -2;
    for (int i = 0; i < seconds; i++) {
        int32_t now = foreground();
        if (now != last) { say("  t=%ds foreground=%08x", i, (unsigned)now); last = now; }
        if (now == want) return 1;
        sleep(1);
    }
    return 0;
}

int main(void)
{
    sceKernelSetProcessName("user-switch-probe.elf");
    out = fopen(LOG_PATH, "a");
    int rc = sceUserServiceInitialize(NULL);
    say("start: UserService init rc=0x%08x", (unsigned)rc);
    int32_t original = foreground(), dummy = find_dummy();
    say("foreground=%08x dummy=%08x", (unsigned)original, (unsigned)dummy);
    list_users("registered", sceUserServiceGetRegisteredUserIdList);
    list_users("logged in", sceUserServiceGetLoginUserIdList);
    if (original < 0 || dummy < 0) { say("missing foreground or dummy user; stopping"); goto done; }

    say("A: launch %s as dummy", TITLE);
    rc = launch_as(dummy);
    say("A: sceSystemServiceLaunchApp rc=0x%08x", (unsigned)rc);
    int switched = watch(dummy, 10);
    say("A: dummy in front: %s", switched ? "YES" : "no");

    if (!switched) {
        rc = sceUserServiceLogin(dummy);
        say("B: sceUserServiceLogin(dummy) rc=0x%08x", (unsigned)rc);
        list_users("logged in", sceUserServiceGetLoginUserIdList);
        rc = launch_as(dummy);
        say("B: sceSystemServiceLaunchApp rc=0x%08x", (unsigned)rc);
        switched = watch(dummy, 10);
        say("B: dummy in front: %s", switched ? "YES" : "no");
    }

    if (foreground() != original) {
        sleep(3);
        say("C: launch %s as original user to return", TITLE);
        rc = launch_as(original);
        say("C: sceSystemServiceLaunchApp rc=0x%08x", (unsigned)rc);
        say("C: original in front: %s", watch(original, 10) ? "YES" : "no (switch back with PS)");
    }
done:
    say("done");
    sceUserServiceTerminate();
    if (out) fclose(out);
    return 0;
}
