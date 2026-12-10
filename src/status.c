#include "status.h"
#include "app_path.h"
#include "core_key.h"
#include "console_user.h"

#include "build_config.h"
#include "log.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <cJSON.h>
#include <qrcodegen.h>

#define LOG_LINES 200

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static char state[32] = "starting", user[64];
static int guilds, dms, attempt;
static long events;
static uint64_t session;
static char qr_url[128], note[256];
static char qr_bits[177 * 177 + 1]; // row-major '1' = dark module
static int qr_size;
#if CORE_LAN
static char log_ring[LOG_LINES][160];
static unsigned log_next;
#endif
static time_t started;

static pthread_mutex_t reinstall_lock = PTHREAD_MUTEX_INITIALIZER;
static char registered_param[512], package_param[512];
static int reinstall_cached, reinstall_reported, reinstall_migrated;
static time_t reinstall_next;

static int read_title(const char *path, char title[256])
{
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0) return 0;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return 0;
    }
    const size_t limit = 16384;
    char *buffer = malloc(limit + 2);
    if (!buffer) { close(fd); return 0; }
    size_t n = 0;
    int ok = 1;
    while (n <= limit) {
        ssize_t r = read(fd, buffer + n, limit + 1 - n);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) { ok = 0; break; }
        if (r == 0) break;
        n += (size_t)r;
    }
    if (close(fd) != 0) ok = 0;
    ok = ok && n <= limit;
    buffer[n] = 0;
    cJSON *param = ok ? cJSON_ParseWithLengthOpts(buffer, n + 1, NULL, 1) : NULL;
    free(buffer);
    const cJSON *localized = cJSON_GetObjectItemCaseSensitive(param, "localizedParameters");
    const cJSON *english = cJSON_GetObjectItemCaseSensitive(localized, "en-US");
    const char *name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(english, "titleName"));
    ok = name && *name && strlen(name) < 256;
    if (ok) snprintf(title, 256, "%s", name);
    cJSON_Delete(param);
    return ok;
}

static int reinstall_needed(void)
{
    struct timespec now;
    int timed = clock_gettime(CLOCK_MONOTONIC, &now) == 0;
    char registered[256] = "", package[256] = "";
    int report = 0, migrated;
    pthread_mutex_lock(&reinstall_lock);
    if ((!*registered_param || !*package_param) && !reinstall_migrated) {
        pthread_mutex_unlock(&reinstall_lock);
        return 0;
    }
    if (!timed || now.tv_sec >= reinstall_next) {
#ifdef __PROSPERO__
        const char *package_path = app_file("sce_sys/param.json");
#else
        const char *package_path = package_param;
#endif
        reinstall_cached = reinstall_migrated ||
                           (read_title(registered_param, registered) && read_title(package_path, package) &&
                            strcmp(registered, package) != 0);
        reinstall_next = timed ? now.tv_sec + 5 : 0;
        report = reinstall_cached && !reinstall_reported;
        if (report) reinstall_reported = 1;
    }
    int needed = reinstall_cached;
    migrated = reinstall_migrated;
    pthread_mutex_unlock(&reinstall_lock);
    // INFO also writes status_log: never hold the session-status lock here.
    if (report) {
        if (migrated)
            log_info_printf("reinstall: data directory migrated; re-add Dcord");
        else
            log_info_printf("reinstall: registered title '%s' differs from package '%s'", registered, package);
    }
    return needed;
}

void status_reinstall_init(const char *registered, const char *package, int migrated)
{
    pthread_mutex_lock(&reinstall_lock);
    registered_param[0] = package_param[0] = 0;
    if (registered && package && strlen(registered) < sizeof registered_param && strlen(package) < sizeof package_param) {
        snprintf(registered_param, sizeof registered_param, "%s", registered);
        snprintf(package_param, sizeof package_param, "%s", package);
    }
    reinstall_cached = 0;
    reinstall_migrated = migrated;
    reinstall_next = 0;
    pthread_mutex_unlock(&reinstall_lock);
    (void)reinstall_needed();
}

void status_account_reset(void)
{
    pthread_mutex_lock(&lock);
    user[0] = qr_url[0] = qr_bits[0] = note[0] = 0;
    guilds = dms = attempt = qr_size = 0;
    events = 0;
#if CORE_LAN
    memset(log_ring, 0, sizeof log_ring);
    log_next = 0;
#endif
    pthread_mutex_unlock(&lock);
}

void status_session_begin(void)
{
    pthread_mutex_lock(&lock);
    ++session;
    snprintf(state, sizeof state, "starting");
    pthread_mutex_unlock(&lock);
}

void status_state(const char *s)
{
    pthread_mutex_lock(&lock);
    snprintf(state, sizeof state, "%s", s);
    if (!started)
        started = time(NULL);
    pthread_mutex_unlock(&lock);
}

void status_qr(const char *url)
{
    static uint8_t qr[qrcodegen_BUFFER_LEN_MAX], tmp[qrcodegen_BUFFER_LEN_MAX];
    int size = 0;
    if (url && qrcodegen_encodeText(url, tmp, qr, qrcodegen_Ecc_LOW, qrcodegen_VERSION_MIN,
                                    qrcodegen_VERSION_MAX, qrcodegen_Mask_AUTO, true))
        size = qrcodegen_getSize(qr);
    pthread_mutex_lock(&lock);
    qr_size = size;
    snprintf(qr_url, sizeof qr_url, "%s", size ? url : "");
    for (int y = 0; y < size; y++)
        for (int x = 0; x < size; x++)
            qr_bits[y * size + x] = qrcodegen_getModule(qr, x, y) ? '1' : '0';
    qr_bits[size * size] = 0;
    pthread_mutex_unlock(&lock);
}

void status_user(const char *name, int g, int d)
{
    pthread_mutex_lock(&lock);
    snprintf(user, sizeof user, "%s", name ? name : "");
    guilds = g;
    dms = d;
    pthread_mutex_unlock(&lock);
}

void status_event(void)
{
    pthread_mutex_lock(&lock);
    events++;
    pthread_mutex_unlock(&lock);
}

void status_log(const char *line)
{
#if CORE_LAN
    pthread_mutex_lock(&lock);
    snprintf(log_ring[log_next % LOG_LINES], sizeof log_ring[0], "%s", line);
    log_next++;
    pthread_mutex_unlock(&lock);
#else
    (void)line;
#endif
}

void status_note(const char *text)
{
    pthread_mutex_lock(&lock);
    snprintf(note, sizeof note, "%s", text ? text : "");
    pthread_mutex_unlock(&lock);
}

void status_attempt(int n)
{
    pthread_mutex_lock(&lock);
    attempt = n;
    pthread_mutex_unlock(&lock);
}

char *status_json(int with_qr, cJSON *update)
{
    int reinstall = reinstall_needed();
    int32_t console_user;
    uint32_t generation, after;
    do {
        generation = console_identity_generation();
        console_user = console_effective_user();
        after = console_identity_generation();
    } while (generation != after);
    cJSON *j = cJSON_CreateObject();
    cJSON_AddNumberToObject(j, "console_user", console_user);
    cJSON_AddNumberToObject(j, "console_generation", generation);
    cJSON_AddBoolToObject(j, "reinstall_needed", reinstall);
    const char *key_error = core_key_error();
    if (*key_error) cJSON_AddStringToObject(j, "key_error", key_error);
    if (update)
        cJSON_AddItemToObject(j, "update", update);
    pthread_mutex_lock(&lock);
    cJSON_AddNumberToObject(j, "api_version", CORE_API_VERSION);
    cJSON_AddStringToObject(j, "version", CORE_VERSION);
    cJSON_AddStringToObject(j, "state", state);
    cJSON_AddNumberToObject(j, "session", (double)session);
    cJSON_AddStringToObject(j, "user", user);
    cJSON_AddNumberToObject(j, "guilds", guilds);
    cJSON_AddNumberToObject(j, "dms", dms);
    cJSON_AddNumberToObject(j, "events", (double)events);
    cJSON_AddNumberToObject(j, "uptime", started ? (double)(time(NULL) - started) : 0);
    // The app asks every second: the QR (about 31 KB) only while it is shown, and only
    // with the key: /api/state is open, and the QR is a sign-in another program could relay.
    if (with_qr && strcmp(state, "login") == 0) {
        cJSON_AddStringToObject(j, "qr_url", qr_url);
        cJSON_AddNumberToObject(j, "qr_size", qr_size);
        cJSON_AddStringToObject(j, "qr", qr_bits);
    }
    cJSON_AddStringToObject(j, "note", note);
    cJSON_AddNumberToObject(j, "attempt", attempt);
#if CORE_LAN // a development build's log, for curl on the LAN; a release has klog only
    cJSON *log = cJSON_AddArrayToObject(j, "log");
    unsigned first = log_next > LOG_LINES ? log_next - LOG_LINES : 0;
    for (unsigned i = first; i < log_next; i++)
        cJSON_AddItemToArray(log, cJSON_CreateString(log_ring[i % LOG_LINES]));
#endif
    pthread_mutex_unlock(&lock);
    char *s = cJSON_PrintUnformatted(j);
    cJSON_Delete(j);
    return s;
}
