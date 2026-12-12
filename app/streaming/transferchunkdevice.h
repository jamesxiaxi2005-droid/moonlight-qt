#pragma once

#include "transferthrottle.h"

#include <QFile>
#include <QIODevice>

// QIODevice Qt pulls upload bytes from, one chunk request at a time.
//
// Why this exists: the old path answered the host with nam()->post(request,
// chunk), which hands Qt a finished buffer. Qt then pushes it as fast as the
// socket allows and the client has no say, so a pause had nothing to hold back.
// Handing Qt a QIODevice instead moves the timing to readData(): returning 0
// there means "no bytes yet, ask me again", not "end of stream", so a paused
// transfer keeps its connection and the host keeps waiting instead of timing
// out and failing the paste.
//
// The device is also where the rate limit lives, so pausing and slowing down
// are the same mechanism at different settings.
class TransferChunkDevice : public QIODevice
{
    Q_OBJECT

public:
    // Takes ownership of file: the request outlives this call, so a stack
    // QFile would be gone before Qt reads the first byte.
    TransferChunkDevice(QFile* file, qint64 offset, qint64 length, QObject* parent = nullptr);
    ~TransferChunkDevice() override;

    void setThrottle(TransferThrottle* throttle) { m_Throttle = throttle; }

    // Bytes handed to Qt so far, which is what the window shows as progress.
    qint64 bytesRead() const { return m_Sent; }
    qint64 length() const { return m_Length; }
    bool complete() const { return m_Sent >= m_Length; }

    bool isSequential() const override { return true; }
    qint64 bytesAvailable() const override;

    // Wakes a paused device. readData() returning 0 keeps the request open but
    // Qt will not poll again until it is told there is something to read.
    void notifyReadable();

protected:
    qint64 readData(char* data, qint64 maxSize) override;
    qint64 writeData(const char* data, qint64 maxSize) override;

private:
    QFile* m_File; // owned
    qint64 m_Offset;
    qint64 m_Length;
    qint64 m_Sent = 0;
    TransferThrottle* m_Throttle = nullptr;
    TransferThrottle m_OwnThrottle;
};
