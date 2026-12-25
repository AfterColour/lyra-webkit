/*
 * Copyright (C) 2026 AfterColour Studios
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. AND ITS CONTRIBUTORS ``AS IS''
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 * THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL APPLE INC. OR ITS CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF
 * THE POSSIBILITY OF SUCH DAMAGE.
 */

#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <wtf/Ref.h>
#include <wtf/ThreadSafeRefCounted.h>
#include <wtf/Vector.h>

namespace WebCore {

// The volume of a page (Page::mediaVolume), applied to finished audio. Above 1 the sound is
// amplified and a peak limiter turns the gain down where a sample would not fit, so that loud
// passages are not clipped. No latency: the limiter looks ahead only inside the buffer it has.
class PageVolumeGain {
public:
    static constexpr float maximum = 3;

    void setVolume(float volume) { m_volume.store(volume, std::memory_order_relaxed); }

    // Nothing to do for the next buffer: it can be left as it is.
    bool isIdle() const { return m_volume.load(std::memory_order_relaxed) == 1 && m_gain == 1 && m_reduction == 1; }

    // `sample(channel, frame)` returns a reference to a float sample (full scale is 1).
    template<typename SampleFunction>
    void process(size_t channels, size_t frames, float sampleRate, const SampleFunction& sample)
    {
        if (!channels || !frames)
            return;

        float target = m_volume.load(std::memory_order_relaxed);
        size_t blocks = (frames + blockSize - 1) / blockSize;
        float blocksPerSecond = std::max(sampleRate, 8000.f) / blockSize;
        float gainStep = maximum / (0.03f * blocksPerSecond); // A new volume comes in within 30 ms.
        float release = 1 / (0.25f * blocksPerSecond);
        float attack = 1 / (0.004f * blocksPerSecond);

        // The gain at the edges of the blocks, and the reduction each block needs.
        m_gains.resize(blocks + 1);
        m_reductions.resize(blocks + 1);
        m_gains[0] = m_gain;
        for (size_t block = 0; block < blocks; ++block)
            m_gains[block + 1] = m_gains[block] < target ? std::min(target, m_gains[block] + gainStep) : std::max(target, m_gains[block] - gainStep);

        std::ranges::fill(m_reductions, 1.f);
        for (size_t block = 0; block < blocks; ++block) {
            float gain = std::max(m_gains[block], m_gains[block + 1]);
            if (gain <= 1)
                continue;
            float peak = 0;
            size_t end = std::min(frames, (block + 1) * blockSize);
            for (size_t channel = 0; channel < channels; ++channel) {
                for (size_t frame = block * blockSize; frame < end; ++frame)
                    peak = std::max(peak, std::abs(sample(channel, frame)));
            }
            if (peak * gain > ceiling) {
                float needed = ceiling / (peak * gain);
                m_reductions[block] = std::min(m_reductions[block], needed);
                m_reductions[block + 1] = std::min(m_reductions[block + 1], needed);
            }
        }
        // Going down starts early, coming back is slow. The first edge continues the last buffer.
        for (size_t edge = blocks; edge; --edge)
            m_reductions[edge - 1] = std::min(m_reductions[edge - 1], m_reductions[edge] + attack);
        m_reductions[0] = m_reduction;
        for (size_t edge = 1; edge <= blocks; ++edge) {
            // Held between the peaks of a low tone, which would be modulated otherwise.
            if (m_reductions[edge] < 1 && m_reductions[edge] <= m_reductions[edge - 1] + release)
                m_hold = 0.03f * blocksPerSecond;
            else if (m_hold > 0) {
                --m_hold;
                m_reductions[edge] = std::min(m_reductions[edge], m_reductions[edge - 1]);
            } else
                m_reductions[edge] = std::min(m_reductions[edge], m_reductions[edge - 1] + release);
        }

        for (size_t block = 0; block < blocks; ++block) {
            size_t begin = block * blockSize;
            size_t end = std::min(frames, begin + blockSize);
            float first = m_gains[block] * m_reductions[block];
            float step = (m_gains[block + 1] * m_reductions[block + 1] - first) / (end - begin);
            bool mayClip = std::max(m_gains[block], m_gains[block + 1]) > 1;
            for (size_t channel = 0; channel < channels; ++channel) {
                for (size_t frame = begin; frame < end; ++frame) {
                    float& value = sample(channel, frame);
                    value *= first + step * (frame - begin);
                    if (mayClip)
                        value = std::clamp(value, -1.f, 1.f);
                }
            }
        }
        m_gain = m_gains[blocks];
        m_reduction = m_reductions[blocks];
    }

private:
    static constexpr size_t blockSize = 64;
    static constexpr float ceiling = 0.98f;

    std::atomic<float> m_volume { 1 };
    // Only the thread that processes audio.
    float m_gain { 1 };
    float m_reduction { 1 };
    float m_hold { 0 };
    Vector<float> m_gains;
    Vector<float> m_reductions;
};

class ThreadSafePageVolumeGain final : public ThreadSafeRefCounted<ThreadSafePageVolumeGain>, public PageVolumeGain {
public:
    static Ref<ThreadSafePageVolumeGain> create() { return adoptRef(*new ThreadSafePageVolumeGain); }

private:
    ThreadSafePageVolumeGain() = default;
};

} // namespace WebCore
