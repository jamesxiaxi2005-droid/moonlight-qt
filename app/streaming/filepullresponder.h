#pragma once

#include "clipboardsync.h"

#include <QByteArray>
#include <QHash>
#include <QObject>
#include <QString>

class QNetworkAccessManager;
class QNetworkReply;
class TransferThrottle;

// Answers the host's chunk requests while it pastes a file this client offered.
//
// The host puts the client's copies on its clipboard as virtual files and
// reads them lazily: Sunshine sends a clipboard frame (wire kind 5) carrying
// {ticket,id,index,offset,length} and waits for the bytes to arrive as
// POST /api/v1/file-transfer/chunk/<ticket> on the paired connection. Without
// that answer the host gives up at its chunk deadline and the paste fails.
//
// Runs inside the clipboard helper process, on its GUI thread.
class FilePullResponder : public QObject
{
    Q_OBJECT

public:
    // Mirrors Sunshine's file_transfer_pull::kMaxChunk.
    static constexpr qint64 MAX_CHUNK_BYTES = 4LL * 1024 * 1024;
    static constexpr int DEFAULT_IDLE_TIMEOUT_MS = 30000;

    explicit FilePullResponder(
        const ClipboardSyncHostContext& hostContext = ClipboardSyncHostContext(),
        QObject* parent = nullptr);
    ~FilePullResponder() override;

    void setHostContext(const ClipboardSyncHostContext& hostContext);
    void setIdleTimeoutMs(int timeoutMs);

    // Local folders that were offered, keyed by offer id. index selects one of
    // the files listed in that offer, in the order the offer listed them.
    void setOfferedFiles(const QString& offerId, const QStringList& localPaths);

    // Shared with the transfer window: pausing sets this throttle to paused,
    // which starves readData() so the live chunk request keeps its connection
    // but stops handing over bytes.
    void setThrottle(TransferThrottle* throttle) { m_Throttle = throttle; }

    static bool parseRequest(const QByteArray& payload, QString& outTicket, QString& outOfferId,
                             int& outIndex, qint64& outOffset, qint64& outLength,
                             QString& outError);

public slots:
    void handleRequest(const QByteArray& payload);

signals:
    void chunkSent(QString ticket, qint64 bytes);
    void chunkFailed(QString ticket, QString error);

private:
    QNetworkAccessManager* nam();
    bool buildChunkUrl(const QString& ticket, QUrl& outUrl) const;
    void replyError(QString ticket, const QString& error);

    ClipboardSyncHostContext m_HostContext;
    int m_IdleTimeoutMs = DEFAULT_IDLE_TIMEOUT_MS;
    QNetworkAccessManager* m_Nam = nullptr;
    QHash<QString, QStringList> m_Offers;
    QHash<QNetworkReply*, QString> m_InFlight;
    TransferThrottle* m_Throttle = nullptr;
};
