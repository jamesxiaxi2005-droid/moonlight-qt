#include "transferthrottle.h"

#include <algorithm>

TransferThrottle::TransferThrottle(qint64 bytesPerSecond)
    : m_BytesPerSecond(std::max<qint64>(0, bytesPerSecond))
{
    m_Burst = m_BytesPerSecond > 0 ? m_BytesPerSecond * kDefaultBurstMs / 1000 : 0;
    m_Credit = m_Burst;
}

void TransferThrottle::setBytesPerSecond(qint64 bytesPerSecond)
{
    m_BytesPerSecond = std::max<qint64>(0, bytesPerSecond);
    m_Burst = m_BytesPerSecond > 0 ? m_BytesPerSecond * kDefaultBurstMs / 1000 : 0;
    m_Credit = std::min(m_Credit, m_Burst);
    if (m_BytesPerSecond == 0) {
        m_Credit = 0;
    }
}

void TransferThrottle::setPaused(bool paused)
{
    if (m_Paused == paused) {
        return;
    }
    m_Paused = paused;
    if (paused) {
        // Drop the accumulated credit so resuming does not burst.
        m_Credit = 0;
        m_LastMs = -1;
    }
}

void TransferThrottle::reset(qint64 nowMs)
{
    m_LastMs = nowMs;
    m_Credit = m_Paused ? 0 : m_Burst;
}

qint64 TransferThrottle::take(qint64 want, qint64 nowMs)
{
    if (m_Paused) {
        m_LastMs = nowMs;
        return 0;
    }
    if (m_BytesPerSecond <= 0) {
        // Unlimited: report the caller's whole request.
        m_LastMs = nowMs;
        return want > 0 ? want : 0;
    }
    if (m_LastMs >= 0 && nowMs > m_LastMs) {
        const qint64 elapsed = nowMs - m_LastMs;
        // Cap the refill so a long stall cannot hand out a huge burst at once.
        const qint64 refill = std::min<qint64>(elapsed * m_BytesPerSecond / 1000, m_Burst);
        m_Credit = std::min<qint64>(m_Burst, m_Credit + refill);
    }
    m_LastMs = nowMs;

    if (want <= 0) {
        const qint64 available = m_Credit;
        m_Credit = 0;
        return available;
    }
    const qint64 granted = std::min(want, m_Credit);
    m_Credit -= granted;
    return granted;
}
