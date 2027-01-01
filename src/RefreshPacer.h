#pragma once

#include <algorithm>
#include <cstdint>

namespace Deki
{

/// Keeps a game at its target frame rate where something else calls it once a
/// screen refresh and does not say how long one is: a browser. Frames go on
/// the whole number of refreshes nearest the target, so each is shown for the
/// same time: a target of 60 runs every refresh at 60 Hz and every second one
/// at 120 and 144.
class RefreshPacer
{
public:
    /// One refresh, at `nowUs`. Whether a frame runs on it.
    bool OnRefresh(uint64_t nowUs, uint32_t targetUs)
    {
        if (m_LastUs == 0)
        {
            m_LastUs = nowUs;
            return true;
        }
        // The time between calls wobbles, and is long after a slow frame or
        // while the page is hidden: an average, of which one is a small part.
        const float interval = static_cast<float>(std::min<uint64_t>(nowUs - m_LastUs, kLongestUs));
        m_LastUs = nowUs;
        m_RefreshUs = m_RefreshUs == 0.0f ? interval : m_RefreshUs + (interval - m_RefreshUs) / 16.0f;

        // Changed only well past the half way, so a screen right between two
        // (90 Hz for 60) stays on one of them.
        const float wanted = static_cast<float>(targetUs) / std::max(m_RefreshUs, 1.0f);
        const float away = wanted - static_cast<float>(m_RefreshesPerFrame);
        if (away > 0.65f || away < -0.65f)
        {
            m_RefreshesPerFrame = std::max<uint32_t>(1u, static_cast<uint32_t>(wanted + 0.5f));
        }

        if (++m_Since < m_RefreshesPerFrame)
        {
            return false;
        }
        m_Since = 0;
        return true;
    }

private:
    static constexpr uint64_t kLongestUs = 50000;

    uint64_t m_LastUs = 0;
    // The time between refreshes, averaged.
    float m_RefreshUs = 0.0f;
    uint32_t m_RefreshesPerFrame = 1;
    uint32_t m_Since = 0;
};

}  // namespace Deki
