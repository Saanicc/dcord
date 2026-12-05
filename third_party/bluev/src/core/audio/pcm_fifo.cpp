// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/audio/pcm_fifo.hpp"

#include <algorithm>
#include <cstring>

namespace bluev
{

namespace
{
std::int16_t toSample(float value)
{
    return static_cast<std::int16_t>(static_cast<std::int32_t>(std::clamp(value, -1.0f, 1.0f) * 32767.0f));
}
} // namespace

void PcmFifo::push(float l, float r)
{
    if (m_size >= kCapacityFrames)
    {
        return;
    }
    m_samples[static_cast<std::size_t>(m_size) * 2] = toSample(l);
    m_samples[static_cast<std::size_t>(m_size) * 2 + 1] = toSample(r);
    m_size++;
}

void PcmFifo::pushSilence(int frames)
{
    frames = std::clamp(frames, 0, kCapacityFrames - m_size);
    while (frames-- > 0)
    {
        if (m_size < kCapacityFrames)
        {
            m_samples[static_cast<std::size_t>(m_size) * 2] = 0;
            m_samples[static_cast<std::size_t>(m_size) * 2 + 1] = 0;
            m_size++;
        }
    }
}

void PcmFifo::dropFront(int frames)
{
    if (frames <= 0)
    {
        return;
    }
    if (frames > m_size)
    {
        frames = m_size;
    }
    m_size -= frames;
    std::memmove(m_samples.data(), m_samples.data() + static_cast<std::size_t>(frames) * 2,
                 static_cast<std::size_t>(m_size) * 4);
}

void PcmFifo::trimTo(int keep, int fade)
{
    keep = std::clamp(keep, 0, m_size);
    const int drop = m_size - keep;

    if (drop <= 0)
    {
        return;
    }
    fade = std::clamp(fade, 0, keep);
    for (int i = 0; i < fade; i++)
    {
        const std::size_t a = static_cast<std::size_t>(i) * 2, b = static_cast<std::size_t>(drop + i) * 2;
        const int w = i + 1, n = fade + 1; // weight of the audio after the cut
        for (int c = 0; c < 2; c++)
        {
            m_samples[b + c] = static_cast<std::int16_t>((m_samples[a + c] * (n - w) + m_samples[b + c] * w) / n);
        }
    }
    dropFront(drop);
}

} // namespace bluev
