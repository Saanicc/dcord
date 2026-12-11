// SPDX-License-Identifier: AGPL-3.0-or-later
// The updater's pure checks: versions, the signed manifest, the release zip.
#include "update.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <mbedtls/ecdsa.h>
#include <mbedtls/sha256.h>
#include <mbedtls/sha512.h>

// ---- Versions ----

typedef struct {
    long n[3];
    char pre[64];
    int dev; // a development build of this number: older than its release
} version;

static int parse_version(const char *s, version *v)
{
    memset(v, 0, sizeof *v);
    for (int i = 0; i < 3; i++) {
        if (!isdigit((unsigned char)*s))
            return -1;
        char *end;
        v->n[i] = strtol(s, &end, 10);
        s = end;
        if (i < 2 && *s++ != '.')
            return -1;
    }
    size_t n = strcspn(s, "+");
    if (n && *s != '-')
        return -1;
    if (n) {
        if (n - 1 >= sizeof v->pre || n == 1)
            return -1;
        memcpy(v->pre, s + 1, n - 1);
        v->pre[n - 1] = 0;
    }
    size_t p = strlen(v->pre);
    if (strcmp(v->pre, "dev") == 0)
        v->pre[0] = 0, v->dev = 1;
    else if (p > 4 && strcmp(v->pre + p - 4, "-dev") == 0)
        v->pre[p - 4] = 0, v->dev = 1;
    for (const char *c = v->pre; *c; c++)
        if (!isalnum((unsigned char)*c) && *c != '.' && *c != '-')
            return -1;
    return 0;
}

int update_version_ok(const char *v)
{
    version x;
    return parse_version(v, &x) == 0;
}

int update_prerelease(const char *v)
{
    version x;
    return parse_version(v, &x) == 0 && (x.pre[0] || x.dev);
}

static int numeric(const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (!isdigit((unsigned char)s[i]))
            return 0;
    return n > 0;
}

static int cmp_pre(const char *a, const char *b)
{
    if (!*a || !*b)
        return !*a - !*b; // none is newer than any
    for (;;) {
        size_t na = strcspn(a, "."), nb = strcspn(b, ".");
        int r;
        if (numeric(a, na) && numeric(b, nb))
            r = na != nb ? (na > nb ? 1 : -1) : strncmp(a, b, na);
        else if (numeric(a, na) != numeric(b, nb))
            r = numeric(a, na) ? -1 : 1;
        else {
            r = strncmp(a, b, na < nb ? na : nb);
            if (!r && na != nb)
                r = na > nb ? 1 : -1;
        }
        if (r)
            return r > 0 ? 1 : -1;
        a += na, b += nb;
        if (!*a || !*b)
            return !*b - !*a; // more identifiers: newer
        a++, b++;
    }
}

int update_version_cmp(const char *a, const char *b)
{
    version x, y;
    if (parse_version(a, &x) != 0 || parse_version(b, &y) != 0)
        return 0;
    for (int i = 0; i < 3; i++)
        if (x.n[i] != y.n[i])
            return x.n[i] > y.n[i] ? 1 : -1;
    int r = cmp_pre(x.pre, y.pre);
    return r ? r : y.dev - x.dev;
}

// ---- The manifest and its signature ----

static int hex_bytes(const char *s, unsigned char *out, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        unsigned v;
        if (!isxdigit((unsigned char)s[2 * i]) || !isxdigit((unsigned char)s[2 * i + 1]) ||
            sscanf(s + 2 * i, "%2x", &v) != 1)
            return -1;
        out[i] = (unsigned char)v;
    }
    return s[2 * n] ? -1 : 0;
}

int update_manifest_parse(const char *text, update_manifest *m)
{
    memset(m, 0, sizeof *m);
    snprintf(m->min_from, sizeof m->min_from, "0.0.0");
    if (strncmp(text, "ps5-discord-update 1\n", 21) != 0)
        return -1;
    int have_sha = 0;
    for (const char *line = text + 21; *line;) {
        size_t n = strcspn(line, "\n");
        char key[32], value[160];
        if (n < sizeof value && sscanf(line, "%31s %159[^\n]", key, value) == 2) {
            if (strcmp(key, "version") == 0)
                snprintf(m->version, sizeof m->version, "%.63s", value);
            else if (strcmp(key, "asset") == 0)
                snprintf(m->asset, sizeof m->asset, "%.127s", value);
            else if (strcmp(key, "size") == 0)
                m->size = strtoull(value, NULL, 10);
            else if (strcmp(key, "sha256") == 0)
                have_sha = hex_bytes(value, m->sha256, 32) == 0;
            else if (strcmp(key, "min_from") == 0)
                snprintf(m->min_from, sizeof m->min_from, "%.63s", value);
        }
        line += n + (line[n] == '\n');
    }
    int asset_ok = m->asset[0] && strspn(m->asset, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") ==
                                      strlen(m->asset);
    return update_version_ok(m->version) && update_version_ok(m->min_from) && asset_ok && m->size && have_sha ? 0 : -1;
}

#define NAMESPACE "ps5-discord-release"
#define APPLICATION "ssh:" NAMESPACE

static void put_string(unsigned char *out, size_t *at, const void *s, size_t n)
{
    out[(*at)++] = (unsigned char)(n >> 24), out[(*at)++] = (unsigned char)(n >> 16);
    out[(*at)++] = (unsigned char)(n >> 8), out[(*at)++] = (unsigned char)n;
    memcpy(out + *at, s, n);
    *at += n;
}

int update_signature_ok(const char *text, size_t len, const unsigned char *sig, size_t sig_len,
                        const unsigned char (*keys)[65], int key_count)
{
    if (sig_len != 69 || !(sig[0] & 0x01)) // the user-presence flag: the key was touched
        return 0;
    // What ssh-keygen -Y sign signs (PROTOCOL.sshsig): the SSHSIG blob with the file's SHA-512.
    unsigned char hash[64], blob[128];
    size_t at = 0;
    mbedtls_sha512((const unsigned char *)text, len, hash, 0);
    memcpy(blob, "SSHSIG", 6);
    at = 6;
    put_string(blob, &at, NAMESPACE, sizeof NAMESPACE - 1);
    put_string(blob, &at, "", 0);
    put_string(blob, &at, "sha512", 6);
    put_string(blob, &at, hash, 64);
    // A FIDO key signs SHA-256(application) || flags || counter || SHA-256(message) (PROTOCOL.u2f).
    unsigned char data[69], digest[32];
    mbedtls_sha256((const unsigned char *)APPLICATION, sizeof APPLICATION - 1, data, 0);
    memcpy(data + 32, sig, 5);
    mbedtls_sha256(blob, at, data + 37, 0);
    mbedtls_sha256(data, sizeof data, digest, 0);

    int ok = 0;
    mbedtls_ecp_group grp;
    mbedtls_ecp_point q;
    mbedtls_mpi r, s;
    mbedtls_ecp_group_init(&grp);
    mbedtls_ecp_point_init(&q);
    mbedtls_mpi_init(&r);
    mbedtls_mpi_init(&s);
    if (mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1) == 0 &&
        mbedtls_mpi_read_binary(&r, sig + 5, 32) == 0 && mbedtls_mpi_read_binary(&s, sig + 37, 32) == 0)
        for (int i = 0; i < key_count && !ok; i++)
            ok = mbedtls_ecp_point_read_binary(&grp, &q, keys[i], 65) == 0 &&
                 mbedtls_ecp_check_pubkey(&grp, &q) == 0 &&
                 mbedtls_ecdsa_verify(&grp, digest, sizeof digest, &q, &r, &s) == 0;
    mbedtls_mpi_free(&s);
    mbedtls_mpi_free(&r);
    mbedtls_ecp_point_free(&q);
    mbedtls_ecp_group_free(&grp);
    return ok;
}
