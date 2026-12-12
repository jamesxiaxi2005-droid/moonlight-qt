#pragma once

#include "clipboardsync.h"

#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QSet>
#include <QString>

class QFile;
class QNetworkAccessManager;
class QNetworkReply;

// One entry of a v2 ("files") offer. path is relative to the offer and uses
// '/' separators; dir entries have size 0 and are not downloaded.
struct FileOfferEntry
{
    QString path;
    qint64 size = 0;
    bool dir = false;
};

struct FileOffer
{
    QString id;
    QString name;
    qint64 size = -1;
    // v2 offers list every entry here; the legacy single-file shape leaves this
    // empty and carries name/size instead.
    QList<FileOfferEntry> entries;
};

// Downloads files the host offers to this client (clipboard wire kind 4,
// FILE_OFFER). The offer is a small JSON descriptor; the bytes stream over the
// paired mTLS HTTPS connection from /api/v1/file-transfer/<id> into
// "<name>.part", which is renamed once the advertised size has arrived.
// Files are never overwritten, never opened, and are marked as coming from
// the internet (Mark-of-the-Web / quarantine) so the OS treats them as such.
//
// Runs inside the clipboard helper process, on its GUI thread.
class FileOfferReceiver : public QObject
{
    Q_OBJECT

public:
    // Mirrors the host's per-file cap (foundation-sunshine file_transfer_store).
    static constexpr qint64 MAX_FILE_BYTES = 4LL * 1024 * 1024 * 1024;
    static constexpr int MAX_ACTIVE_TRANSFERS = 4;
    static constexpr int MAX_FILE_NAME_CHARS = 180;
    // Aborts a download after this long without any data (not a total cap).
    static constexpr int DEFAULT_IDLE_TIMEOUT_MS = 30000;

    explicit FileOfferReceiver(
        const ClipboardSyncHostContext& hostContext = ClipboardSyncHostContext(),
        QObject* parent = nullptr);
    ~FileOfferReceiver() override;

    void setHostContext(const ClipboardSyncHostContext& hostContext);
    void setDownloadDirectory(const QString& directory);
    QString downloadDirectory() const;
    void setIdleTimeoutMs(int timeoutMs);

    // <Downloads>/Sunshine Transfers, the folder the other Foundation clients use.
    static QString defaultDownloadDirectory();
    static bool parseOffer(const QByteArray& payload, FileOffer& outOffer, QString& outError);
    // v2 "files" offers: {version:2, id, type:"files", source, total_size,
    // files:[{path,size,dir,mtime}]}
    static bool parseMultiFileOffer(const QJsonObject& obj, FileOffer& outOffer, QString& outError);
    static QString sanitizeFileName(const QString& name);
    // A path in directory that neither exists nor has a pending ".part".
    static QString uniqueTargetPath(const QString& directory, const QString& fileName);
    static bool markFromInternet(const QString& path);

    int activeTransfers() const;

    // Pauses or resumes one download. Pausing aborts the reply and keeps the
    // .part file; resuming re-requests the remainder with a Range header. The
    // host answers 206 for a partial request, and twice in the same file when
    // it does not support ranges, which the resume path detects and handles.
    // Returns false when the id is unknown or already in that state.
    bool setPaused(const QString& id, bool paused);
    bool isPaused(const QString& id) const;

public slots:
    void handleOffer(const QByteArray& payload);

signals:
    void transferStarted(QString id, QString name, qint64 size);
    // Emitted while bytes arrive, throttled in the receiver: a user watching a
    // slow copy needs to see that it is moving, and a toast per read chunk
    // would replace itself faster than it can be read.
    void transferProgress(QString id, QString name, qint64 written, qint64 total);
    void transferFinished(QString id, QString name, QString path);
    void transferFailed(QString id, QString name, QString error);
    // A pause the receiver could not apply is reported instead of silently
    // leaving the row claiming a state the download is not in.
    void pauseRejected(QString id, QString reason);

private:
    struct PendingEntry
    {
        QString offerId;
        QString name;
        qint64 size = 0;
        int index = -1; // -1 = legacy single-file route without an index
    };

    struct Transfer
    {
        FileOffer offer;
        QString finalPath;
        QString partPath;
        QFile* file = nullptr;
        qint64 written = 0;
        // Last moment a progress signal went out, so a fast link does not emit
        // once per read.
        qint64 lastProgressMs = 0;
        QString failure;
        // Resume support. A paused transfer keeps its .part file, drops the
        // reply, and re-requests from this offset when resumed.
        bool paused = false;
        bool serverSupportsRange = false;
        PendingEntry pending;
    };

    QNetworkAccessManager* nam();
    bool buildDownloadUrl(const QString& id, QUrl& outUrl) const;
    // v2 offers serve each entry from /api/v1/file-transfer/<id>/<index>.
    bool buildEntryUrl(const QString& id, int index, QUrl& outUrl) const;
    // Starts downloads for a parsed offer, spreading entries over the
    // concurrency limit with a queue.
    void startOfferDownloads(const FileOffer& offer);
    void pumpQueue();
    void onReadyRead(QNetworkReply* reply);
    void onFinished(QNetworkReply* reply);
    void fail(const FileOffer& offer, const QString& error);

    ClipboardSyncHostContext m_HostContext;
    QString m_DownloadDirectory;
    int m_IdleTimeoutMs = DEFAULT_IDLE_TIMEOUT_MS;
    QNetworkAccessManager* m_Nam = nullptr;
    QHash<QNetworkReply*, Transfer> m_Transfers;
    QSet<QString> m_SeenOfferIds;
    QList<PendingEntry> m_Pending;
};
