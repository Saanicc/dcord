// SPDX-License-Identifier: AGPL-3.0-or-later
#include "playing.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cJSON.h>

#include "http.h"
#include "log.h"

#define APPMETA "/system_data/priv/appmeta" // the console's copy of each title's param file
#define OWN_TITLE "PPSA99072"

static char *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    char *buf = malloc(65537); // param files are a few KB
    size_t n = buf ? fread(buf, 1, 65536, f) : 0;
    fclose(f);
    if (buf)
        buf[n] = 0;
    *len = n;
    return buf;
}

// A name cut at cap bytes may end inside a UTF-8 character, and Discord drops a frame with
// broken UTF-8: drop the partial character.
static void utf8_cut(char *s)
{
    size_t n = strlen(s), i = n;
    while (i > 0 && ((unsigned char)s[i - 1] & 0xC0) == 0x80)
        i--;
    if (i == 0)
        return;
    unsigned char lead = (unsigned char)s[i - 1];
    size_t want = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : lead >= 0xC0 ? 2 : 1;
    if (n - (i - 1) < want)
        s[i - 1] = 0;
}

static int from_json(const char *data, char *name, size_t cap)
{
    cJSON *j = cJSON_Parse(data);
    cJSON *loc = cJSON_GetObjectItem(j, "localizedParameters");
    cJSON *lang = cJSON_GetObjectItem(loc, "en-US");
    const char *def = cJSON_GetStringValue(cJSON_GetObjectItem(loc, "defaultLanguage"));
    if (!lang && def)
        lang = cJSON_GetObjectItem(loc, def);
    const char *title = cJSON_GetStringValue(cJSON_GetObjectItem(lang, "titleName"));
    int ok = title && title[0];
    if (ok)
        snprintf(name, cap, "%s", title);
    cJSON_Delete(j);
    return ok ? 0 : -1;
}

static uint32_t le32(const unsigned char *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

// param.sfo: a header, 16-byte entries (key offset, format, length, max, data offset).
static int from_sfo(const unsigned char *b, size_t n, char *name, size_t cap)
{
    if (n < 20 || memcmp(b, "\0PSF", 4) != 0)
        return -1;
    size_t keys = le32(b + 8), data = le32(b + 12), count = le32(b + 16);
    for (size_t i = 0; i < count && 20 + 16 * (i + 1) <= n; i++) {
        const unsigned char *e = b + 20 + 16 * i;
        size_t key = keys + (e[0] | e[1] << 8), len = le32(e + 4), at = data + le32(e + 12);
        if (key > n - 6 || at > n || len > n - at)
            return -1;
        if (memcmp(b + key, "TITLE", 6) == 0) {
            snprintf(name, cap, "%.*s", (int)strnlen((const char *)b + at, len), (const char *)b + at);
            return name[0] ? 0 : -1;
        }
    }
    return -1;
}

int playing_title_name(const char *dir, const char *title, char *name, size_t cap)
{
    char path[256];
    size_t len;
    snprintf(path, sizeof path, "%s/%s/param.json", dir, title);
    char *buf = slurp(path, &len);
    int r = buf ? from_json(buf, name, cap) : -1;
    if (!buf) {
        snprintf(path, sizeof path, "%s/%s/param.sfo", dir, title);
        if ((buf = slurp(path, &len)))
            r = from_sfo((const unsigned char *)buf, len, name, cap);
    }
    free(buf);
    if (r == 0)
        utf8_cut(name);
    return r;
}

#ifdef __PROSPERO__
int sceSystemServiceGetAppIdOfRunningBigApp(void);
int sceSystemServiceGetAppTitleId(int app_id, char *title_id);
#endif

int playing_title(char title[16])
{
    int own = 0;
    title[0] = 0;
#ifdef __PROSPERO__
    int id = sceSystemServiceGetAppIdOfRunningBigApp();
    if (id < 0 || sceSystemServiceGetAppTitleId(id, title) != 0)
        title[0] = 0;
    own = strcmp(title, OWN_TITLE) == 0;
    if (own || strncmp(title, "NPXS", 4) == 0)
        title[0] = 0;
#endif
    return own;
}

void playing_now(char title[16], char *name, size_t cap)
{
    name[0] = 0;
    playing_title(title);
#ifdef __PROSPERO__
    static char last_title[16], last_name[128];
    if (!title[0])
        return;
    if (strcmp(title, last_title) != 0) {
        snprintf(last_title, sizeof last_title, "%s", title);
        if (playing_title_name(APPMETA, title, last_name, sizeof last_name) != 0)
            last_name[0] = 0; // no "Playing PPSA01325"
    }
    snprintf(name, cap, "%s", last_name);
#else
    (void)cap;
#endif
}

int playing_concept_id(const char *dir, const char *title, char out[16])
{
    char path[256];
    size_t len;
    snprintf(path, sizeof path, "%s/%s/param.json", dir, title);
    char *buf = slurp(path, &len);
    cJSON *j = buf ? cJSON_Parse(buf) : NULL;
    cJSON *v = cJSON_GetObjectItem(j, "conceptId");
    char id[32] = "";
    if (cJSON_IsString(v))
        snprintf(id, sizeof id, "%s", v->valuestring);
    else if (cJSON_IsNumber(v) && v->valuedouble > 0 && v->valuedouble < 1e15)
        snprintf(id, sizeof id, "%.0f", v->valuedouble);
    size_t n = strlen(id);
    int ok = n > 0 && n < 16 && strspn(id, "0123456789") == n;
    memcpy(out, id, ok ? n + 1 : 1); // n < 16 when ok
    if (!ok)
        out[0] = 0;
    cJSON_Delete(j);
    free(buf);
    return ok ? 0 : -1;
}

#define STORE_ROLE "\"role\":\"MASTER\",\"type\":\"IMAGE\",\"url\":\""
#define STORE_IMAGES "https://image.api.playstation.com/"

int playing_store_icon(const char *page, char *out, size_t cap)
{
    // ponytail: text search in the store page; it breaks if Sony changes the page, and the
    // lookup then falls back to prosperopatches.
    const char *p = page ? strstr(page, STORE_ROLE STORE_IMAGES) : NULL;
    if (!p)
        return -1;
    p += strlen(STORE_ROLE);
    size_t n = strspn(p, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789:/._-");
    if (p[n] != '"' || n <= strlen(STORE_IMAGES) || n >= cap)
        return -1;
    memcpy(out, p, n);
    out[n] = 0;
    return 0;
}

// ASCII case folding, ignoring trademark signs (also after cJSON decodes \u escapes).
static unsigned char catalog_char(const unsigned char **p)
{
    while (strncmp((const char *)*p, "\xe2\x84\xa2", 3) == 0 ||
           strncmp((const char *)*p, "\xc2\xae", 2) == 0)
        *p += **p == 0xe2 ? 3 : 2;
    unsigned char ch = **p;
    if (ch)
        (*p)++;
    return ch >= 'A' && ch <= 'Z' ? ch + ('a' - 'A') : ch;
}

static int catalog_name(const char *a, const char *b)
{
    if (!a || !b)
        return 0;
    const unsigned char *p = (const unsigned char *)a, *q = (const unsigned char *)b;
    unsigned char x, y;
    do {
        x = catalog_char(&p);
    } while (x == ' ');
    do {
        y = catalog_char(&q);
    } while (y == ' ');
    while (x && x == y) {
        x = catalog_char(&p);
        y = catalog_char(&q);
    }
    while (x == ' ')
        x = catalog_char(&p);
    while (y == ' ')
        y = catalog_char(&q);
    return !x && !y;
}

static void catalog_object(playing_catalog *c)
{
    c->object[c->used] = 0;
    cJSON *j = cJSON_Parse(c->object);
    const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(j, "id"));
    const char *hash = cJSON_GetStringValue(cJSON_GetObjectItem(j, "icon_hash"));
    int match = catalog_name(c->name, cJSON_GetStringValue(cJSON_GetObjectItem(j, "name")));
    cJSON *alias, *aliases = cJSON_GetObjectItem(j, "aliases");
    if (cJSON_IsArray(aliases))
        cJSON_ArrayForEach(alias, aliases)
            match |= catalog_name(c->name, cJSON_GetStringValue(alias));
    if (match && id && id[0] && strlen(id) < sizeof c->id && strspn(id, "0123456789") == strlen(id) &&
        hash && strlen(hash) == 32 && strspn(hash, "0123456789abcdef") == 32) {
        memcpy(c->id, id, strlen(id) + 1);
        memcpy(c->hash, hash, sizeof c->hash);
    }
    cJSON_Delete(j);
}

int playing_catalog_feed(playing_catalog *c, const void *data, size_t len)
{
    const unsigned char *p = data;
    for (size_t i = 0; i < len && !c->id[0]; i++) {
        unsigned char ch = p[i];
        if (!c->started) {
            if (ch == ' ' || ch == '\r' || ch == '\n' || ch == '\t')
                continue;
            c->started = 1;
            if (ch != '[')
                return 0;
            c->depth = 1;
            continue;
        }
        if (!c->depth)
            continue;
        if (!c->string && ch == '{' && c->depth == 1) {
            c->collecting = 1;
            c->used = 0;
            c->oversized = 0;
        }
        if (c->collecting && !c->oversized) {
            if (c->used < sizeof c->object - 1)
                c->object[c->used++] = (char)ch;
            else
                c->oversized = 1;
        }
        if (c->string) {
            if (c->escape)
                c->escape = 0;
            else if (ch == '\\')
                c->escape = 1;
            else if (ch == '"')
                c->string = 0;
        } else if (ch == '"') {
            c->string = 1;
        } else if (ch == '{' || ch == '[') {
            c->depth++;
        } else if (ch == '}' || ch == ']') {
            c->depth--;
            if (c->collecting && c->depth == 1) {
                if (!c->oversized)
                    catalog_object(c);
                c->collecting = 0;
            }
        }
    }
    return !c->id[0];
}

int playing_catalog_url(const playing_catalog *c, char *out, size_t cap)
{
    static const char prefix[] = "https://cdn.discordapp.com/app-icons/", suffix[] = ".png?size=512";
    size_t n = strlen(c->id);
    if (!n || sizeof prefix + n + 1 + 32 + sizeof suffix - 1 > cap)
        return -1;
    memcpy(out, prefix, sizeof prefix - 1);
    size_t at = sizeof prefix - 1;
    memcpy(out + at, c->id, n);
    at += n;
    out[at++] = '/';
    memcpy(out + at, c->hash, 32);
    memcpy(out + at + 32, suffix, sizeof suffix);
    return 0;
}

int playing_icon_url(const char *lookup_json, char *out, size_t cap)
{
    cJSON *j = cJSON_Parse(lookup_json);
    const char *url = cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(j, "metadata"), "icon"));
    int ok = cJSON_IsTrue(cJSON_GetObjectItem(j, "success")) && url && strncmp(url, "https://", 8) == 0 &&
             (size_t)snprintf(out, cap, "%s", url) < cap;
    cJSON_Delete(j);
    return ok ? 0 : -1;
}

int playing_asset(const char *assets_json, char *out, size_t cap)
{
    cJSON *j = cJSON_Parse(assets_json);
    const char *path = cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(j, 0), "external_asset_path"));
    int ok = path && path[0] && (size_t)snprintf(out, cap, "mp:%s", path) < cap;
    cJSON_Delete(j);
    return ok ? 0 : -1;
}

static pthread_mutex_t cover_lock = PTHREAD_MUTEX_INITIALIZER;
// The last few titles' covers: a title in the table was looked up or is being looked up.
#define COVERS 4
static struct {
    char title[16], cover[512];
    unsigned used, gen; // gen: which lookup owns the entry (a stale one never writes)
} covers[COVERS];
static unsigned cover_clock;

typedef struct {
    char title[16];
    char *token;
    unsigned gen;
} lookup;

// Discord's proxy turns an image URL into an asset ("mp:external/..."). 0 when it did.
static int to_asset(const char *icon, const char *token, char *asset, size_t cap)
{
    cJSON *urls = cJSON_CreateObject();
    cJSON_AddItemToArray(cJSON_AddArrayToObject(urls, "urls"), cJSON_CreateString(icon));
    char *body = cJSON_PrintUnformatted(urls);
    cJSON_Delete(urls);
    http_response a = body ? http_post_json("/applications/" PLAYING_APP_ID "/external-assets", body, token)
                           : (http_response){.status = -1};
    int ok = a.status == 200 && playing_asset(a.body, asset, cap) == 0;
    if (!ok) {
        asset[0] = 0;
        LOG("playing: no cover from Discord (%d)", a.status);
    }
    free(a.body);
    free(body);
    return ok ? 0 : -1;
}

static int catalog_allowed(const char *host)
{
    return strcmp(host, "discord.com") == 0;
}

static int catalog_sink(void *user, const void *data, size_t len)
{
    return playing_catalog_feed(user, data, len);
}

static void *look_up(void *arg)
{
    lookup *l = arg;
    char path[64], icon[400] = "", asset[512] = "", concept[16];
    // Discord's own game list first: Sony's hosts are blocked by DNS on most jailbroken consoles.
    char name[128] = "";
    if (!asset[0] && l->title[0] && playing_title_name(APPMETA, l->title, name, sizeof name) == 0 && name[0]) {
        playing_catalog *c = calloc(1, sizeof *c); // 64 KiB: not on this thread's stack
        if (c) {
            c->name = name;
            // A matched sink deliberately stops http_get_url (which then returns -1).
            int status = http_get_url("https://discord.com/api/v9/applications/detectable", catalog_allowed,
                                      32ULL * 1024 * 1024, catalog_sink, c);
            if (playing_catalog_url(c, icon, sizeof icon) == 0)
                to_asset(icon, l->token, asset, sizeof asset);
            else // started=0: the reply was not the list (an error page, a timeout)
                LOG("playing: not in Discord catalog: %s (%d, started=%d)", name, status, c->started);
            free(c);
        }
    }
    // Then PS5 titles on prosperopatches, PS4 (CUSA) on orbispatches: the same API.
    if (!asset[0]) {
        const char *host = strncmp(l->title, "CUSA", 4) == 0 ? "orbispatches.com" : "prosperopatches.com";
        snprintf(path, sizeof path, "/api/lookup?titleid=%s", l->title);
        http_response r = http_get(host, path);
        if (r.status == 200 && playing_icon_url(r.body, icon, sizeof icon) == 0)
            to_asset(icon, l->token, asset, sizeof asset);
        else
            LOG("playing: no cover for %s (%d)", l->title, r.status);
        free(r.body);
    }
    // Last Sony's own store: the console's param file names the game's store page (PS5).
    if (!asset[0] && playing_concept_id(APPMETA, l->title, concept) == 0) {
        snprintf(path, sizeof path, "/en-us/concept/%s", concept);
        http_response s = http_get("store.playstation.com", path);
        if (s.status == 200 && playing_store_icon(s.body, icon, sizeof icon) == 0)
            to_asset(icon, l->token, asset, sizeof asset);
        else
            LOG("playing: no store icon for %s (%d)", l->title, s.status);
        free(s.body);
    }
    pthread_mutex_lock(&cover_lock);
    for (int i = 0; i < COVERS; i++)
        if (covers[i].gen == l->gen && strcmp(covers[i].title, l->title) == 0)
            snprintf(covers[i].cover, sizeof covers[i].cover, "%s", asset);
    pthread_mutex_unlock(&cover_lock);
    free(l->token);
    free(l);
    return NULL;
}

void playing_cover(const char *title, const char *token, char *out, size_t cap)
{
    out[0] = 0;
    if (!PLAYING_APP_ID[0] || !title[0])
        return;
    pthread_mutex_lock(&cover_lock);
    int slot = -1, oldest = 0;
    for (int i = 0; i < COVERS; i++) {
        if (strcmp(covers[i].title, title) == 0)
            slot = i;
        if (covers[i].used < covers[oldest].used)
            oldest = i;
    }
    int start = slot < 0;
    if (start) { // the least recently asked title makes room
        slot = oldest;
        snprintf(covers[slot].title, sizeof covers[slot].title, "%s", title);
        covers[slot].cover[0] = 0;
        covers[slot].gen = cover_clock + 1;
    } else {
        snprintf(out, cap, "%s", covers[slot].cover);
    }
    covers[slot].used = ++cover_clock;
    unsigned gen = covers[slot].gen;
    pthread_mutex_unlock(&cover_lock);
    lookup *l = start ? malloc(sizeof *l) : NULL;
    if (!l)
        return;
    snprintf(l->title, sizeof l->title, "%s", title);
    l->gen = gen;
    l->token = strdup(token);
    pthread_t t;
    if (!l->token || pthread_create(&t, NULL, look_up, l) != 0) {
        free(l->token);
        free(l);
        return;
    }
    pthread_detach(t);
}
