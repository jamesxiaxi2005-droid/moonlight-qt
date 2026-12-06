#pragma once

#include "clipboardsync.h"

#include <QByteArray>
#include <QJsonArray>
#include <QObject>
#include <QString>
#include <QStringList>

// Offers files this client copied to the host, the way Foundation Sunshine
// expects: metadata only, no bytes.
//
// The host lists what we send, puts the copies on its clipboard as virtual
// files and reads them lazily — when something on the host pastes, Sunshine
// asks for one chunk at a time (wire kind 5) and this client answers on the
// paired HTTPS connection (see FilePullResponder). Nothing is uploaded up
// front, which is also why the host has no batch-upload endpoint at all.
//
// The offer JSON and its checks mirror the host's inbound parser
// (foundation-panel src-tauri/src/file_transfer/inbound.rs::parse_offer):
// a 64 lower-case hex id, a non-empty "files" array, every parent folder
// listed before its children, Windows-safe path components, and a total that
// matches the entries.
//
// Runs inside the clipboard helper process, on its GUI thread.
class FileOfferSender : public QObject
{
    Q_OBJECT

public:
    // Mirror the host's limits.
    static constexpr int MAX_ENTRIES = 10000;
    static constexpr int MAX_RELATIVE_PATH_UNITS = 259;
    static constexpr int MAX_DEPTH = 32;
    static constexpr qint64 MAX_FILE_BYTES = 4LL * 1024 * 1024 * 1024;

    explicit FileOfferSender(QObject* parent = nullptr);

    // A fresh 64 lower-case hex id, the shape the host validates.
    static QString makeOfferId();

    // Expands the given paths into offer entries, parents first. Returns the
    // relative paths in the same order, which is what the host indexes into.
    static bool buildEntries(const QStringList& paths, QJsonArray& outEntries,
                             QStringList& outRelativePaths, QStringList& outLocalPaths,
                             qint64& outTotal, QString& outError);

    // A path component the host accepts (its valid_component).
    static bool isSafeComponent(const QString& name);

    // Builds the offer JSON. Empty on failure.
    QByteArray buildOffer(const QStringList& paths, QString& outOfferId, QStringList& outLocalPaths,
                          QString& outError) const;

public slots:
    // Offers the given paths. Emits offerReady with the frame payload, or
    // failed when nothing could be offered.
    void offer(const QStringList& paths);

signals:
    // A complete offer is ready: the payload for a file-list frame, the id, and
    // the local paths in entry order (for answering chunk requests).
    void offerReady(QByteArray payload, QString offerId, QStringList localPaths);
    void failed(QString error);

private:
    static bool appendPath(const QString& absolute, const QString& relative, int depth,
                           QJsonArray& outEntries, QStringList& outRelativePaths,
                           QStringList& outLocalPaths, qint64& outTotal, QString& outError);
};
