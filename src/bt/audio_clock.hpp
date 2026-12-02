// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include <algorithm>
#include <cstdint>

// A 48 kHz source clock. An empty live source (captured == 0) owns its
// timeline: capture arrives in bursts, so silence would duplicate late PCM.
// Only a closed source (captured < 0) permits clocked call-only output.
class BtAudioClock
{
  public:
    int frames(std::int64_t nowUs, int captured, int capacity)
    {
        if (captured > 0)
        {
            m_next = std::max(m_next, nowUs) + static_cast<std::int64_t>(captured) * 1000000 / 48000;
            return captured;
        }
        if (captured == 0)
        {
            // Do not backfill live-source gaps if it subsequently closes.
            m_next = std::max(m_next, nowUs);
            return 0;
        }
        if (m_next == 0) m_next = nowUs;
        if (nowUs <= m_next) return 0;
        const auto due = (nowUs - m_next) * 48000 / 1000000;
        const int n = static_cast<int>(std::min<std::int64_t>(due, capacity));
        if (due > capacity) m_next = nowUs; // stay live after a stall
        else m_next += static_cast<std::int64_t>(n) * 1000000 / 48000;
        return n;
    }
  private:
    std::int64_t m_next = 0;
};
