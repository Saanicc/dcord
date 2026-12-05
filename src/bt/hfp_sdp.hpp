// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include <algorithm>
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
        if (!matches(pdu.data(), pdu.size(), transaction) || pdu.size() < 8) return false;
        // Some peers overstate the total length or append padding. Every field
        // consumed below must still fit both the frame and the declared envelope.
        const std::size_t declared = (pdu[3] << 8) | pdu[4];
        const std::size_t end = std::min(pdu.size(), declared + 5);
        if (end < 8) return false;
        const std::size_t count = (pdu[5] << 8) | pdu[6];
        if (count > end - 8 || attributes.size() + count > 4096) return false;
        const std::size_t length = pdu[7 + count];
        if (length > 16 || length > end - 8 - count) return false;
        std::vector<std::uint8_t> next(pdu.begin() + 8 + count, pdu.begin() + 8 + count + length);
        attributes.insert(attributes.end(), pdu.begin() + 7, pdu.begin() + 7 + count);
        continuation = std::move(next);
        return true;
    }

    static bool matches(const std::uint8_t* p, std::size_t n, unsigned transaction)
    {
        return n >= 5 && p[0] == 7 && static_cast<unsigned>((p[1] << 8) | p[2]) == transaction;
    }

    struct Element { unsigned type; const std::uint8_t* data; std::size_t size; };
    static bool element(const std::uint8_t*& p, std::size_t& n, Element& e)
    {
        if (!n) return false;
        const unsigned header = *p++; --n;
        e.type = header >> 3;
        const unsigned size = header & 7;
        e.size = e.type == 0 ? 0 : std::size_t{1} << size;
        if (size >= 5)
        {
            const unsigned bytes = 1u << (size - 5);
            if (n < bytes) return false;
            e.size = 0;
            for (unsigned i = 0; i < bytes; ++i) e.size = (e.size << 8) | *p++;
            n -= bytes;
        }
        if (e.size > n) return false;
        e.data = p; p += e.size; n -= e.size;
        return true;
    }
    static bool rfcomm(const Element& e)
    {
        if (e.type != 3) return false;
        if (e.size == 2) return e.data[0] == 0 && e.data[1] == 3;
        if (e.size == 4) return e.data[0] == 0 && e.data[1] == 0 && e.data[2] == 0 && e.data[3] == 3;
        static const std::uint8_t uuid[] = {0,0,0,3,0,0,0x10,0,0x80,0,0,0x80,0x5f,0x9b,0x34,0xfb};
        return e.size == sizeof uuid && std::equal(e.data, e.data + e.size, uuid);
    }
    static bool scan(const std::uint8_t* p, std::size_t n, int depth, int& channel)
    {
        if (depth > 8 || n > 4096) return false;
        while (n)
        {
            Element e;
            if (!element(p, n, e)) return false;
            if (e.type != 6) continue;
            auto fields = e.data; auto left = e.size;
            Element uuid, port;
            if (element(fields, left, uuid) && rfcomm(uuid) && element(fields, left, port) &&
                port.type == 1 && (port.size == 1 || port.size == 2))
            {
                unsigned value = port.data[0];
                if (port.size == 2) value = (value << 8) | port.data[1];
                if (value >= 1 && value <= 30) channel = value;
            }
            // The enclosing element supplies a trusted boundary: malformed
            // contents cannot invalidate an independent sibling descriptor.
            scan(e.data, e.size, depth + 1, channel);
        }
        return true;
    }
    int contextualChannel() const
    {
        if (!continuation.empty()) return 0;
        auto p = attributes.data(); auto n = attributes.size();
        Element lists;
        if (!element(p, n, lists) || lists.type != 6 || n) return 0;
        p = lists.data; n = lists.size;
        int result = 0;
        while (n)
        {
            Element record;
            if (!element(p, n, record)) return 0;
            if (record.type != 6) continue;
            auto fields = record.data; auto left = record.size;
            while (left)
            {
                Element id, value;
                if (!element(fields, left, id) || !element(fields, left, value)) break;
                if (id.type == 1 && id.size == 2 && id.data[0] == 0 && id.data[1] == 4 && value.type == 6)
                    scan(value.data, value.size, 0, result);
            }
        }
        return result;
    }
    int channel() const
    {
        int result = 0;
        return continuation.empty() && scan(attributes.data(), attributes.size(), 0, result) ? result : 0;
    }
};
