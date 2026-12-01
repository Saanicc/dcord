// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>
#include <utility>

// One bounded ServiceSearchAttribute transaction, including continuation state.
struct HfpSdpReply
{
    std::vector<std::uint8_t> attributes, continuation;
    bool append(const std::vector<std::uint8_t>& pdu, unsigned transaction)
    {
        if (pdu.size() < 8 || pdu[0] != 7 ||
            static_cast<unsigned>((pdu[1] << 8) | pdu[2]) != transaction ||
            static_cast<std::size_t>((pdu[3] << 8) | pdu[4]) != pdu.size() - 5) return false;
        const std::size_t count = (pdu[5] << 8) | pdu[6];
        if (count > pdu.size() - 8 || attributes.size() + count > 4096) return false;
        const std::size_t length = pdu[7 + count];
        if (length > 16 || pdu.size() != 8 + count + length || (count == 0 && length != 0)) return false;
        std::vector<std::uint8_t> next(pdu.begin() + 8 + count, pdu.end());
        if (!next.empty() && next == continuation) return false;
        attributes.insert(attributes.end(), pdu.begin() + 7, pdu.begin() + 7 + count);
        continuation = std::move(next);
        return true;
    }

    static bool scan(const std::uint8_t* p, std::size_t n, int depth, int& channel)
    {
        if (depth > 8) return false;
        while (n)
        {
            const unsigned type = *p >> 3, size = *p & 7;
            ++p; --n;
            std::size_t length = type == 0 ? 0 : std::size_t{1} << size;
            if (size >= 5)
            {
                const unsigned bytes = 1u << (size - 5);
                if (n < bytes) return false;
                length = 0;
                for (unsigned i = 0; i < bytes; ++i) length = (length << 8) | *p++;
                n -= bytes;
            }
            if (length > n) return false;
            if (type == 6)
            {
                if (length == 5 && p[0] == 0x19 && p[1] == 0 && p[2] == 3 && p[3] == 8 && p[4] > 0 && p[4] <= 30)
                    channel = p[4];
                if (!scan(p, length, depth + 1, channel)) return false;
            }
            p += length; n -= length;
        }
        return true;
    }
    int channel() const
    {
        int result = 0;
        return continuation.empty() && scan(attributes.data(), attributes.size(), 0, result) ? result : 0;
    }
};
