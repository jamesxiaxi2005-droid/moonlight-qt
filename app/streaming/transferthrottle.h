#pragma once

#include <QtGlobal>

// Token bucket that decides how many bytes may leave right now.
//
// Used by both directions of the transfer window: the download side feeds it
// from its read loop, the upload side from the streaming QIODevice that Qt
// pulls from. Keeping the arithmetic in one place means the pause semantics
// are identical on both sides instead of two half-matching implementations.
//
// Paused is not a special case of the rate: a paused bucket hands out nothing
// no matter how much credit it has accumulated, and the credit does not grow
// while paused. Otherwise resuming would burst out everything the link could
// have carried, which is exactly what the user paused to avoid.
class TransferThrottle
{
public:
    // bytesPerSecond <= 0 means unlimited.
    explicit TransferThrottle(qint64 bytesPerSecond = 0);

    void setBytesPerSecond(qint64 bytesPerSecond);
    qint64 bytesPerSecond() const { return m_BytesPerSecond; }

    void setPaused(bool paused);
    bool paused() const { return m_Paused; }

    // Bytes allowed for this call, consuming that much credit. want <= 0 asks
    // for everything currently available, which the upload device needs when
    // Qt hands it an arbitrary buffer size.
    qint64 take(qint64 want, qint64 nowMs);

    // Credit the bucket as if it had been idle since the previous sample. The
    // caller passes the current monotonic millisecond count; time going
    // backwards re-bases instead of producing negative credit.
    void reset(qint64 nowMs);

private:
    static constexpr qint64 kDefaultBurstMs = 100;

    qint64 m_BytesPerSecond;
    bool m_Paused = false;
    qint64 m_Credit = 0;
    qint64 m_LastMs = -1;
    qint64 m_Burst = 0;
};
