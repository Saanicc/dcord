// SPDX-License-Identifier: AGPL-3.0-or-later
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <unistd.h>

#include "../third_party/bluev/src/core/bluetooth/sdp_server.cpp"

namespace bluev
{
void logLine(const char*, ...) {}
}

static void expect(const std::uint8_t* request, std::uint32_t n,
                   const std::uint8_t* expected, int expectedLength)
{
    std::uint8_t out[512] = {};
    const int result = bluev::handleSdpRequest(request, n, out, sizeof out);
    assert(result == expectedLength);
    assert(std::memcmp(out, expected, static_cast<std::size_t>(result)) == 0);
}

int main()
{
    // Bound a regression to the old endless walk, including when run outside make test.
    alarm(2);
    std::uint8_t bad[21] = {};
    FILE* f = std::fopen("tests/data/sdp-r0-6.bin", "rb");
    assert(f);
    const auto n = std::fread(bad, 1, sizeof bad, f);
    assert(n == 20 && !std::ferror(f) && std::feof(f));
    assert(std::fclose(f) == 0);
    const std::uint8_t error[] = {0x01, 0x6f, 0x01, 0, 2, 0, 3};
    expect(bad, n, error, sizeof error);
    bad[0] = 0x02; // ServiceSearch uses the same pattern walker.
    expect(bad, n, error, sizeof error);

    // Every variable-length encoding: fits exactly, truncated header, short payload.
    const std::uint8_t headers[][8] = {
        {0x35, 3, 0, 0, 0}, {0x36, 0, 3, 0, 0, 0}, {0x37, 0, 0, 0, 3, 0, 0, 0}};
    for (std::uint32_t h = 2; h <= 5; h += h == 2 ? 1 : 2) {
        const auto* p = headers[h == 2 ? 0 : h == 3 ? 1 : 2];
        std::uint32_t len = 0;
        assert(bluev::deHeader(p, h + 3, &len) == static_cast<int>(h) && len == 3);
        assert(bluev::deHeader(p, h - 1, &len) == 0);
        assert(bluev::deHeader(p, h + 2, &len) == 0);
    }
    for (unsigned low = 0xfb; low <= 0xff; low++) {
        const std::uint8_t header[] = {0x37, 0xff, 0xff, 0xff, static_cast<std::uint8_t>(low)};
        std::uint32_t len = 0;
        // The old elen + 5 comparison wrapped and accepted these huge lengths
        // with only five bytes available, or with INT32_MAX bytes available.
        // UINT32_MAX would instead hit the old signed-avail early rejection.
        assert(bluev::deHeader(header, sizeof header, &len) == 0);
        assert(bluev::deHeader(header, INT32_MAX, &len) == 0);
    }

    // Attribute-range walker: a near-4-GiB child cannot wrap its cursor either.
    const std::uint8_t attributeBad[] = {0x04, 0x6f, 1, 0, 14, 0, 1, 0, 1, 0xff, 0xff,
                                       0x35, 5, 0x0f, 0xff, 0xff, 0xff, 0xfb, 0};
    expect(attributeBad, sizeof attributeBad, error, sizeof error);

    const std::uint8_t search[] = {2, 0x12, 0x34, 0, 8, 0x35, 3, 0x19, 0x11, 0x0a, 0, 1, 0};
    const std::uint8_t answer[] = {3, 0x12, 0x34, 0, 9, 0, 1, 0, 1, 0, 1, 0, 1, 0};
    expect(search, sizeof search, answer, sizeof answer);
    const std::uint8_t attribute[] = {4, 0x12, 0x34, 0, 12, 0, 1, 0, 1, 0xff, 0xff,
                                    0x35, 3, 0x09, 0, 0, 0};
    const std::uint8_t attributeAnswer[] = {5, 0x12, 0x34, 0, 14, 0, 11, 0x36, 0, 8,
                                          0x09, 0, 0, 0x0a, 0, 1, 0, 1, 0};
    expect(attribute, sizeof attribute, attributeAnswer, sizeof attributeAnswer);
    const std::uint8_t combined[] = {6, 0x12, 0x34, 0, 13, 0x35, 3, 0x19, 0x11, 0x0a,
                                   0xff, 0xff, 0x35, 3, 0x09, 0, 0, 0};
    const std::uint8_t combinedAnswer[] = {7, 0x12, 0x34, 0, 17, 0, 14, 0x36, 0, 11,
                                         0x36, 0, 8, 0x09, 0, 0, 0x0a, 0, 1, 0, 1, 0};
    expect(combined, sizeof combined, combinedAnswer, sizeof combinedAnswer);
    // Empty or nonmatching ranges still require a complete sequence header.
    for (const auto& ranges : {std::initializer_list<std::uint8_t>{0x35,0},
                               std::initializer_list<std::uint8_t>{0x35,3,0x09,0xff,0xff}})
    {
        for (int capacity : {-1, 0, 1, 2, 3})
        {
            std::uint8_t out[4] = {0xa5,0xa5,0xa5,0xa5};
            int consumed = 0;
            const int result = bluev::buildAttributes(bluev::kRecords[0], ranges.begin(), ranges.size(),
                                                      &consumed, out, capacity);
            assert(result == (capacity < 3 ? -1 : 3));
            if (capacity < 3)
            {
                for (auto byte : out) assert(byte == 0xa5);
            }
            else assert(out[0] == 0x36 && out[1] == 0 && out[2] == 0 && out[3] == 0xa5);
        }
    }
    alarm(0);
    std::puts("sdp server ok");
}
