// SPDX-License-Identifier: AGPL-3.0-or-later
// Host regression harness: all USB/device operations are fake. No device access.
#include <assert.h>
#include <dev/usb/usb.h>
#include <dev/usb/usb_ioctl.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "../tools/ds5-usb-bridge/ds5_usb_owner.h"

static char test_directory[128];
static int fake_open(const char *, int, ...);
static int fake_close(int);
static int fake_ioctl(int, unsigned long, ...);
static int fake_usleep(useconds_t);
static int fake_clock_gettime(clockid_t, struct timespec *);
#define open fake_open
#define close fake_close
#define ioctl fake_ioctl
#define usleep fake_usleep
#define clock_gettime fake_clock_gettime
// Override concatenated persistent paths via
// fopen/rename/unlink wrappers, keeping production paths and API unchanged.
#undef DS5_USB_OWNER_DIR
#define DS5_USB_OWNER_DIR "/host-ds5-test"
static FILE *fake_fopen(const char *, const char *);
static int fake_rename(const char *, const char *);
static int fake_unlink(const char *);
#define fopen fake_fopen
#define rename fake_rename
#define unlink fake_unlink
#include "../tools/ds5-usb-bridge/ds5_usb.c"
#undef open
#undef close
#undef ioctl
#undef usleep
#undef clock_gettime
#undef fopen
#undef rename
#undef unlink

static uint64_t fake_ms = 1000;
static int devices, reset_count, reset_fd, discovered_fd, callbacks_called;
static int no_serial, serial_read_failure, fail_identity_save, detach_attempts;
static int plug_fd, notifications_sent, route_callbacks;
static int fake_open(const char *path, int flags, ...)
{
    (void)flags;
    if (devices && !strcmp(path, "/dev/ugen0.1")) return 101; // Other pad first.
    if (devices > 1 && !strcmp(path, "/dev/ugen0.2")) return 102; // Owned pad.
    errno = ENOENT;
    return -1;
}
static int fake_close(int fd) { assert(fd == 101 || fd == 102); return 0; }
static int fake_usleep(useconds_t delay) { fake_ms += delay / 1000; return 0; }
static int fake_clock_gettime(clockid_t clock_id, struct timespec *ts)
{
    (void)clock_id;
    ts->tv_sec = (time_t)(fake_ms / 1000);
    ts->tv_nsec = (long)(fake_ms % 1000) * 1000000;
    return 0;
}
static int fake_ioctl(int fd, unsigned long op, ...)
{
    va_list args;
    va_start(args, op);
    void *arg = va_arg(args, void *);
    va_end(args);
    if (op == USB_GET_DEVICE_DESC) {
        struct usb_device_descriptor *d = arg;
        memset(d, 0, sizeof *d);
        USETW(d->idVendor, 0x054c);
        USETW(d->idProduct, 0x0ce6);
        d->iSerialNumber = no_serial ? 0 : 1;
        return 0;
    }
    if (op == USB_DO_REQUEST) {
        struct usb_ctl_request *r = arg;
        uint8_t serial[] = {6, 3, 'P', 0, fd == 101 ? 'A' : 'B', 0};
        unsigned n = UGETW(r->ucr_request.wLength);
        if (serial_read_failure == 1 || (serial_read_failure == 2 && n > 2)) {
            errno = EIO;
            return -1;
        }
        assert(n == 2 || n == sizeof serial);
        memcpy(r->ucr_data, serial, n);
        r->ucr_actlen = (uint16_t)n;
        return 0;
    }
    if (op == USB_GET_CONFIG) { *(int *)arg = 0; return 0; }
    if (op == USB_GET_ALTINTERFACE) return 0;
    if (op == USB_IFACE_DRIVER_DETACH) {
        ++detach_attempts; // Stop after admission; tests need no fake audio stream.
        errno = EIO;
        return -1;
    }
    if (op == USB_GET_FULL_DESC) {
        // Two compatible audio streams plus HID, enough to verify handback.
        uint8_t desc[] = {9,2,0,0,3,1,0,0x80,50,
            9,4,0,1,1,1,2,0,0, 7,0x24,1,0,0,1,0,
            11,0x24,2,1,2,2,16,1,0x80,0xbb,0, 7,5,0x81,1,196,0,4,
            9,4,1,1,1,1,2,0,0, 7,0x24,1,0,0,1,0,
            11,0x24,2,1,4,2,16,1,0x80,0xbb,0, 7,5,0x02,1,128,1,4,
            9,4,2,0,2,3,0,0,0, 7,5,0x83,3,64,0,1, 7,5,0x04,3,64,0,1};
        ds5_put_le(desc + 2, sizeof desc, 2);
        struct usb_gen_descriptor *d = arg;
        assert(d->ugd_maxlen >= sizeof desc);
        memcpy(d->ugd_data, desc, sizeof desc);
        d->ugd_actlen = sizeof desc;
        discovered_fd = fd;
        return 0;
    }
    if (op == USB_DEVICEENUMERATE) { ++reset_count; reset_fd = fd; return 0; }
    if (op == USB_IFACE_DRIVER_ACTIVE) return 0;
    if (op == USB_GET_PLUGTIME) { plug_fd = fd; *(uint32_t *)arg = fd == 101 ? 222 : 123; return 0; }
    if (op == USB_FS_START) return 0;
    errno = EIO;
    return -1;
}
static void map_path(const char *path, char out[512])
{
    const char *prefix = "/host-ds5-test";
    assert(!strncmp(path, prefix, strlen(prefix)));
    snprintf(out, 512, "%s%s", test_directory, path + strlen(prefix));
}
static FILE *fake_fopen(const char *path, const char *mode)
{
    if (fail_identity_save && !strcmp(path, IDENTITY_PATH ".tmp")) {
        errno = EACCES;
        return NULL;
    }
    char mapped[512]; map_path(path, mapped); return fopen(mapped, mode);
}
static int fake_rename(const char *a, const char *b)
{
    char from[512], to[512]; map_path(a, from); map_path(b, to); return rename(from, to);
}
static int fake_unlink(const char *path)
{
    char mapped[512]; map_path(path, mapped); return unlink(mapped);
}
int32_t sceKernelSendNotificationRequest(int a, void *b, size_t c, int d)
{
    (void)a; (void)b; (void)c; (void)d; ++notifications_sent; return 0;
}
static void callback(void *user, const char *line)
{
    assert(user == &callbacks_called && line);
    ++callbacks_called;
}
static size_t playback(void *user, int16_t *stereo, size_t frames)
{
    (void)user;
    for (size_t i = 0; i < frames * 2; ++i) stereo[i] = 1234;
    return frames;
}
static void observe_jack(int plugged)
{
    memset(g.data[HID_IN][0], 0, 64);
    g.data[HID_IN][0][0] = 1;
    g.data[HID_IN][0][54] = (uint8_t)plugged;
    g.lengths[HID_IN][0] = 64;
    process_hid();
}
static void expect_output(int audible)
{
    assert(submit_output(102, 2) == 0);
    assert(ds5_usb_sample(g.data[2][0]) == (audible ? 1234 : 0));
}
static void test_callback_lifetime(void)
{
    // R3-4: a completed run must leave no callback or context for recovery.
    devices = 0;
    ds5_usb_callbacks cb = {.log = callback};
    assert(ds5_usb_run(NULL, &cb, &callbacks_called, NULL) == DS5_USB_ERROR);
    assert(callbacks_called && !g.callbacks.log && !g.user);
    int previous = callbacks_called;
    assert(ds5_usb_recover() == DS5_USB_ERROR);
    assert(callbacks_called == previous);
}

static void test_physical_identity(void)
{
    devices = 2;
    struct usb_device_descriptor d = {0};
    assert(fake_ioctl(102, USB_GET_DEVICE_DESC, &d) == 0);
    assert(read_identity(102, &d, &owned_identity) == 0 && save_identity() == 0);
    ds5_usb_identity saved = owned_identity;
    memset(&owned_identity, 0, sizeof owned_identity);
    assert(ds5_usb_recover() == DS5_USB_OK);
    assert(reset_count == 1 && reset_fd == 102 && discovered_fd == 102);
    assert(ds5_usb_identity_equal(&saved, &owned_identity));
    assert(ds5_usb_replug_state() == 1 && plug_fd == 102); // A has a different plug time.

    // Prefer B when present; fall back to A after a complete identity scan misses B.
    devices = 1;
    assert(verify_handback() == 0 && discovered_fd == 101);
    assert(!ds5_usb_identity_valid(&owned_identity));
    owned_identity = saved;
    assert(save_identity() == 0);
    assert(ds5_usb_recover() == DS5_USB_OK && reset_count == 2 && reset_fd == 101);
    // A valid saved B must not prevent resetting an EP0-wedged controller.
    owned_identity = saved;
    assert(save_identity() == 0);
    devices = 2;
    serial_read_failure = 2;
    assert(verify_handback() == 0 && discovered_fd == 101);
    assert(!ds5_usb_identity_valid(&owned_identity));
    owned_identity = saved;
    assert(save_identity() == 0);
    assert(ds5_usb_recover() == DS5_USB_OK && reset_count == 3 && reset_fd == 101);
    assert(!ds5_usb_identity_valid(&owned_identity));
    serial_read_failure = 0;

    // Truncated/missing records also clear stale in-memory B and use first-match recovery.
    FILE *file = fake_fopen(IDENTITY_PATH, "wb");
    assert(file && fwrite(&saved, 1, 3, file) == 3 && fclose(file) == 0);
    assert(ds5_usb_recover() == DS5_USB_OK && reset_count == 4 && reset_fd == 101);
    assert(!ds5_usb_identity_valid(&owned_identity));
    assert(fake_unlink(IDENTITY_PATH) == 0);
    owned_identity = saved;
    assert(ds5_usb_recover() == DS5_USB_OK && reset_count == 5 && reset_fd == 101);
    assert(!ds5_usb_identity_valid(&owned_identity));
    assert(verify_handback() == 0 && discovered_fd == 101);
}

static void test_identity_read_failure(void)
{
    const ds5_usb_identity zero = {0};
    for (int failure = 0; failure < 3; ++failure) {
        no_serial = failure == 0;
        serial_read_failure = failure; // First request fails at 1; full descriptor fails at 2.
        struct usb_device_descriptor d = {0};
        assert(fake_ioctl(102, USB_GET_DEVICE_DESC, &d) == 0);
        ds5_usb_identity id;
        memset(&id, 0xff, sizeof id);
        assert(read_identity(102, &d, &id) == -1);
        assert(!memcmp(&id, &zero, sizeof id));
    }
    no_serial = serial_read_failure = 0;
}

static void route_callback(void *user, int headphones, int muted)
{
    (void)user; (void)headphones; (void)muted;
    ++route_callbacks;
}

static void test_route_completion(void)
{
    memset(&g, 0, sizeof g);
    g.config.notifications = 1;
    g.callbacks.route = route_callback;
    g.applied = -1;
    g.notified_headphones = g.sent_headphones = 1;
    g.route_dirty = 1;
    int notices = notifications_sent, routes = route_callbacks;
    complete_route(0); // Old headphone-on request completes after unplug.
    assert(g.applied == -1 && !g.handoffs && g.route_dirty);
    assert(notifications_sent == notices && route_callbacks == routes);
    g.route_dirty = 0;
    complete_route(0); // Bounced back to the same route: no duplicate handoff.
    assert(g.applied == 1 && !g.handoffs && notifications_sent == notices);
    assert(route_callbacks == routes + 1);
    g.sent_headphones = 0;
    complete_route(0);
    assert(g.applied == 0 && g.handoffs == 1 && notifications_sent == notices + 1);
    g.applied = -1; // Mic-only change invalidates playback, not the notified headphone route.
    complete_route(0);
    assert(g.applied == 0 && g.handoffs == 1 && notifications_sent == notices + 1);
    memset(&g.callbacks, 0, sizeof g.callbacks);
}

static void test_best_effort_identity(void)
{
    devices = 1;
    ds5_usb_config config;
    ds5_usb_default_config(&config);
    config.notifications = 0;
    // Every case must reach driver detach even when identity cannot be established.
    // Seed a stale identity first, to exercise replacement/removal as well.
    for (int failure = 0; failure < 3; ++failure) {
        owned_identity = (ds5_usb_identity){.vid = {0x4c, 5}, .pid = {0xe6, 0x0c},
            .serial = {6, 3, 'P', 0, 'B', 0}};
        assert(save_identity() == 0);
        no_serial = failure == 0;
        serial_read_failure = failure == 1;
        fail_identity_save = failure == 2;
        int before = detach_attempts;
        // The fake detach deliberately fails; reaching it proves takeover admission.
        assert(ds5_usb_run(&config, NULL, NULL, NULL) == DS5_USB_ERROR);
        assert(detach_attempts == before + 1);
        assert(!ds5_usb_identity_valid(&owned_identity));
        assert(ds5_usb_handback_verified()); // Unknown-identity verification still works.
        ds5_usb_identity loaded;
        assert(load_identity(&loaded) == -1 && !ds5_usb_identity_valid(&loaded));
        int resets = reset_count;
        assert(ds5_usb_recover() == DS5_USB_OK && reset_count == resets + 1 && reset_fd == 101);
        no_serial = serial_read_failure = fail_identity_save = 0;
    }
    (void)fake_unlink(IDENTITY_PATH);
}

static void test_jack_bounce(void)
{
    // R3-2: fast unplug/reinsert cannot reuse applied=1 or an old completion.
    memset(&g, 0, sizeof g);
    g.config.headphone_gain_q15 = 32768;
    g.callbacks.playback = playback;
    g.headphones = g.observed = g.applied = 1;
    expect_output(1);
    observe_jack(0); expect_output(0);
    observe_jack(1); expect_output(0);
    fake_ms += 99; observe_jack(1); expect_output(0);
    fake_ms += 1; observe_jack(1); expect_output(0);
    g.applied = 1; // Old transfer completion while a fresh route is still dirty.
    expect_output(0);
    assert(submit_route(102) == 0); expect_output(0);
    g.busy[HID_OUT] = 0; g.applied = g.sent_headphones;
    expect_output(1);
    memset(&g.callbacks, 0, sizeof g.callbacks);
}

void ds5_usb_runtime_tests(void)
{
    strcpy(test_directory, "/tmp/ds5-runtime-XXXXXX");
    assert(mkdtemp(test_directory));
    test_callback_lifetime();
    test_physical_identity();
    test_identity_read_failure();
    test_best_effort_identity();
    test_route_completion();
    test_jack_bounce();
    fake_unlink(DS5_USB_OWNER_DIR "/" DS5_USB_HANDBACK);
    assert(rmdir(test_directory) == 0);
}
#ifdef DS5_USB_RUNTIME_TEST_MAIN
int main(void) { ds5_usb_runtime_tests(); return 0; }
#endif
