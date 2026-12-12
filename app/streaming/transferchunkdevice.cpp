#include "transferchunkdevice.h"

#include <QDateTime>
#include <algorithm>

TransferChunkDevice::TransferChunkDevice(QFile* file, qint64 offset, qint64 length, QObject* parent)
    : QIODevice(parent), m_File(file), m_Offset(offset), m_Length(length)
{
    m_OwnThrottle.setBytesPerSecond(0);
    m_Throttle = &m_OwnThrottle;
    open(QIODevice::ReadOnly | QIODevice::Unbuffered);
}

TransferChunkDevice::~TransferChunkDevice()
{
    delete m_File;
}

qint64 TransferChunkDevice::bytesAvailable() const
{
    if (m_Sent >= m_Length) {
        return 0;
    }
    return m_Length - m_Sent + QIODevice::bytesAvailable();
}

void TransferChunkDevice::notifyReadable()
{
    emit readyRead();
}

qint64 TransferChunkDevice::readData(char* data, qint64 maxSize)
{
    if (maxSize <= 0 || m_Sent >= m_Length) {
        return m_Sent >= m_Length ? -1 : 0;
    }
    if (m_File == nullptr || !m_File->isOpen()) {
        return -1;
    }

    const qint64 remaining = m_Length - m_Sent;
    qint64 budget = std::min(maxSize, remaining);
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    const qint64 granted = m_Throttle->take(budget, nowMs);
    if (granted <= 0) {
        // Paused or out of credit. 0 means "nothing right now"; the caller is
        // expected to come back, and the request stays open.
        return 0;
    }
    budget = std::min(budget, granted);

    if (!m_File->seek(m_Offset + m_Sent)) {
        return -1;
    }
    const qint64 got = m_File->read(data, budget);
    if (got <= 0) {
        return -1;
    }
    m_Sent += got;
    return got;
}

qint64 TransferChunkDevice::writeData(const char*, qint64)
{
    return -1;
}
