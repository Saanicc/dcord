// SPDX-License-Identifier: AGPL-3.0-or-later
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static size_t malloc_calls, largest_realloc;
static void *idat_allocation;

static void *test_malloc(size_t n)
{
    malloc_calls++;
    return malloc(n);
}

static void *test_realloc(void *p, size_t n)
{
    if (n > largest_realloc)
        largest_realloc = n;
    void *grown = realloc(p, n);
    if (grown)
        idat_allocation = grown;
    return grown;
}

static void test_free(void *p)
{
    if (p == idat_allocation)
        idat_allocation = NULL;
    free(p);
}

#define malloc test_malloc
#define realloc test_realloc
#define free test_free
#include "../src/png_circle.c"
#undef malloc
#undef realloc
#undef free

static size_t fixture(const char *path, unsigned char *data, size_t cap)
{
    FILE *f = fopen(path, "rb");
    assert(f);
    const size_t n = fread(data, 1, cap, f);
    assert(!ferror(f) && n < cap && feof(f));
    assert(fclose(f) == 0);
    return n;
}

static void reject(const unsigned char *png, size_t n)
{
    unsigned char *rgba = NULL;
    int w = 7, h = 9;
    malloc_calls = largest_realloc = 0;
    assert(png_decode(png, n, &rgba, &w, &h) == -1);
    assert(!rgba && w == 7 && h == 9);
    // IDAT accumulation is allowed; invalid IHDR must never reach image allocation.
    assert(malloc_calls == 0 && largest_realloc <= n && !idat_allocation);
}

static void transparency(void)
{
    for (int type = 0; type <= 2; type += 2) {
        unsigned char png[1024], raw[] = {0, 7, 8, 9, 7, 8, 10};
        unsigned char ihdr[13] = {0}, key[] = {0, 7, 0, 8, 0, 9};
        put32(ihdr, 2); put32(ihdr + 4, 1);
        ihdr[8] = 8; ihdr[9] = (unsigned char)type;
        if (!type) { raw[1] = 7; raw[2] = 8; }
        unsigned char compressed[128] = {0x78, 0x01, 1};
        unsigned raw_size = type ? 7 : 3;
        compressed[3] = (unsigned char)raw_size;
        compressed[4] = 0;
        compressed[5] = (unsigned char)~raw_size;
        compressed[6] = 255;
        memcpy(compressed + 7, raw, raw_size);
        put32(compressed + 7 + raw_size, (uint32_t)adler32(1, raw, raw_size));
        size_t size = raw_size + 11;
        FILE *f = fmemopen(png, sizeof png, "wb");
        assert(f && fwrite("\x89PNG\r\n\x1a\n", 1, 8, f) == 8);
        assert(chunk(f, "IHDR", ihdr, 13) == 0);
        assert(chunk(f, "tRNS", key, type ? 6 : 2) == 0);
        assert(chunk(f, "IDAT", compressed, (size_t)size) == 0);
        assert(chunk(f, "IEND", NULL, 0) == 0);
        long n = ftell(f);
        assert(fclose(f) == 0);
        unsigned char *rgba = NULL;
        int w = 0, h = 0;
        assert(png_decode(png, (size_t)n, &rgba, &w, &h) == 0 && w == 2 && h == 1);
        assert(rgba[3] == 0 && rgba[7] == 255);
        free(rgba);
        // The 16-bit key must be representable in the accepted 8-bit sample format.
        png[41] = 1;
        reject(png, (size_t)n);
    }
}

int main(void)
{
    transparency();
    unsigned char png[8192];
    size_t n = fixture("tests/data/png-r0-4.bin", png, sizeof png);
    assert(n == 87);
    reject(png, n);

    // Reuse the existing avatar asset for the successful decode and header mutations.
    n = fixture("app/assets/overlay/avatar_none.png", png, sizeof png);
    unsigned char *rgba = NULL;
    int w = 0, h = 0;
    assert(png_decode(png, n, &rgba, &w, &h) == 0 && w == 106 && h == 106);
    free(rgba);
    assert(!idat_allocation);

    // Duplicate IHDR before IDAT, then after IDAT, even with valid dimensions.
    unsigned char duplicate[sizeof png + 25];
    memcpy(duplicate, png, 33);
    memcpy(duplicate + 33, png + 8, 25);
    memcpy(duplicate + 58, png + 33, n - 33);
    reject(duplicate, n + 25);
    memcpy(duplicate, png, n - 12);
    memcpy(duplicate + n - 12, png + 8, 25);
    memcpy(duplicate + n + 13, png + n - 12, 12);
    reject(duplicate, n + 25);

    // The old len >= 13 check accepted an oversized IHDR. Preserve chunk framing
    // and CRC so rejection depends on the exact 13-byte IHDR requirement.
    memcpy(duplicate, png, 29); // signature, length, type, 13-byte IHDR data
    put32(duplicate + 8, 14);
    duplicate[29] = 0;
    put32(duplicate + 30, (uint32_t)crc32(0, duplicate + 12, 18));
    memcpy(duplicate + 34, png + 33, n - 33);
    reject(duplicate, n + 1);

    // Length 12, oversized dimensions, bit depth, unsupported type and interlace
    // mutations already failed on the old decoder. Keep the new checks only:
    // the old decoder ignored nonzero compression (26) and filter (27) methods.
    const size_t fields[] = {26, 27};
    for (size_t i = 0; i < sizeof fields / sizeof *fields; i++) {
        png[fields[i]] = 1;
        put32(png + 29, (uint32_t)crc32(0, png + 12, 17));
        reject(png, n);
        png[fields[i]] = 0;
    }
    put32(png + 29, (uint32_t)crc32(0, png + 12, 17));

    // The old decoder accepted IDAT before IHDR when a later IHDR supplied valid
    // dimensions. Keep that IHDR: omitting it also failed on the old decoder.
    // Reorder the existing asset's chunks as [signature][IDAT][IHDR][IEND].
    assert(be32(png + 33) == n - 57 && !memcmp(png + 37, "IDAT", 4));
    memcpy(duplicate, png, 8);
    memcpy(duplicate + 8, png + 33, n - 45);
    memcpy(duplicate + n - 37, png + 8, 25);
    memcpy(duplicate + n - 12, png + n - 12, 12);
    reject(duplicate, n);
    // R1-3: png_circle must write valid CRCs for every chunk, including empty IEND.
    {
        unsigned char circle[65536];
        FILE *mem = fmemopen(circle, sizeof circle, "wb");
        assert(mem);
        assert(png_circle(png, n, 32, mem) == 0);
        long out_len = ftell(mem);
        assert(out_len > 33 && fclose(mem) == 0);
        size_t at = 8;
        int saw_iend = 0;
        while (at + 12 <= (size_t)out_len) {
            uint32_t clen = be32(circle + at);
            assert(clen <= (size_t)out_len - at - 12);
            uint32_t got_crc = be32(circle + at + 8 + clen);
            uint32_t want_crc = (uint32_t)crc32(0, circle + at + 4, 4 + clen);
            assert(got_crc == want_crc);
            if (!memcmp(circle + at + 4, "IEND", 4)) {
                assert(clen == 0 && got_crc == 0xae426082u);
                saw_iend = 1;
                at += 12;
                break;
            }
            at += 12 + (size_t)clen;
        }
        assert(saw_iend && at == (size_t)out_len);
        unsigned char *out_rgba = NULL;
        int ow = 0, oh = 0;
        assert(png_decode(circle, (size_t)out_len, &out_rgba, &ow, &oh) == 0 && ow == 32 && oh == 32);
        free(out_rgba);
    }

    puts("png decode ok");
    return 0;
}
