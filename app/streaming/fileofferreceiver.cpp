#include "fileofferreceiver.h"

#include "backend/pairedcertificate.h"
#include "clipboardlogging.h"

#include <QDir>
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QSslConfiguration>
#include <QStandardPaths>
#include <QStorageInfo>
#include <QUrl>

#include <cmath>

#ifdef Q_OS_MACOS
#include <ctime>
#include <sys/xattr.h>
#endif

namespace {

const QString kDownloadPathPrefix = QStringLiteral("/api/v1/file-transfer/");

bool isOfferId(const QString& id)
{
    static const QRegularExpression idRegex(QStringLiteral("^[a-f0-9]{64}$"));
    return idRegex.match(id).hasMatch();
}

bool isForbiddenFileNameChar(QChar c)
{
    const char16_t u = c.unicode();
    if (u < 0x20 || u == 0x7F) {
        return true;
    }
    // Bidirectional overrides can disguise "txt.exe" as "exe.txt".
    if (u == 0x200E || u == 0x200F || (u >= 0x202A && u <= 0x202E) ||
        (u >= 0x2066 && u <= 0x2069)) {
        return true;
    }
    return QStringLiteral("<>:\"/\\|?*").contains(c);
}

void chopTrailingDotsAndSpaces(QString& name)
{
    while (name.endsWith(QLatin1Char('.')) || name.endsWith(QLatin1Char(' '))) {
        name.chop(1);
    }
}

bool isReservedDeviceName(const QString& name)
{
    static const QRegularExpression reserved(
        QStringLiteral("^(CON|PRN|AUX|NUL|(COM|LPT)[0-9\\x{00B9}\\x{00B2}\\x{00B3}])$"),
        QRegularExpression::CaseInsensitiveOption);
    const QString base = name.section(QLatin1Char('.'), 0, 0).trimmed();
    return reserved.match(base).hasMatch();
}

} // namespace

FileOfferReceiver::FileOfferReceiver(const ClipboardSyncHostContext& hostContext, QObject* parent)
    : QObject(parent), m_HostContext(hostContext)
{
}

FileOfferReceiver::~FileOfferReceiver()
{
    m_Pending.clear();
    const auto transfers = m_Transfers;
    m_Transfers.clear();
    for (auto it = transfers.cbegin(); it != transfers.cend(); ++it) {
        QNetworkReply* reply = it.key();
        disconnect(reply, nullptr, this, nullptr);
        reply->abort();
        it->file->close();
        QFile::remove(it->partPath);
        delete it->file;
        delete reply;
    }
}

void FileOfferReceiver::setHostContext(const ClipboardSyncHostContext& hostContext)
{
    if (m_HostContext.address == hostContext.address &&
        m_HostContext.httpsPort == hostContext.httpsPort &&
        m_HostContext.serverCertificate == hostContext.serverCertificate &&
        m_HostContext.clientCertificate == hostContext.clientCertificate &&
        m_HostContext.clientPrivateKey == hostContext.clientPrivateKey) {
        return;
    }

    // Queued entries and transfers in flight belong to the previous identity.
    m_Pending.clear();
    const QList<QNetworkReply*> replies = m_Transfers.keys();
    for (QNetworkReply* reply : replies) {
        auto it = m_Transfers.find(reply);
        if (it != m_Transfers.end()) {
            it->failure = QStringLiteral("host connection changed");
            reply->abort();
        }
    }
    delete m_Nam;
    m_Nam = nullptr;
    m_HostContext = hostContext;
}

void FileOfferReceiver::setDownloadDirectory(const QString& directory)
{
    m_DownloadDirectory = directory;
}

QString FileOfferReceiver::downloadDirectory() const
{
    return m_DownloadDirectory.isEmpty() ? defaultDownloadDirectory() : m_DownloadDirectory;
}

void FileOfferReceiver::setIdleTimeoutMs(int timeoutMs)
{
    m_IdleTimeoutMs = timeoutMs;
}

QString FileOfferReceiver::defaultDownloadDirectory()
{
    QString base = QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);
    if (base.isEmpty()) {
        base = QDir::homePath();
    }
    return QDir(base).filePath(QStringLiteral("Sunshine Transfers"));
}

bool FileOfferReceiver::parseOffer(const QByteArray& payload, FileOffer& outOffer,
                                   QString& outError)
{
    QJsonParseError parseError{};
    const QJsonDocument doc = QJsonDocument::fromJson(payload, &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
        outError = QStringLiteral("bad JSON");
        return false;
    }

    const QJsonObject obj = doc.object();
    const QString type = obj.value(QStringLiteral("type")).toString();
    // v2 offers from the host carry the full entry list under "files"; only
    // "send"-sourced single-file offers use the legacy flat shape with
    // name/size/download_url. Anything else used to be dropped here, which
    // silently disabled every clipboard file paste.
    if (!type.isEmpty() && type != QStringLiteral("file")) {
        if (type != QStringLiteral("files")) {
            outError = QStringLiteral("unsupported offer type");
            return false;
        }
        return parseMultiFileOffer(obj, outOffer, outError);
    }

    const QString id = obj.value(QStringLiteral("id")).toString();
    if (!isOfferId(id)) {
        outError = QStringLiteral("invalid offer id");
        return false;
    }

    const QJsonValue sizeValue = obj.value(QStringLiteral("size"));
    const double size = sizeValue.toDouble(-1);
    if (!sizeValue.isDouble() || !std::isfinite(size) || size < 0 || std::floor(size) != size ||
        size > static_cast<double>(MAX_FILE_BYTES)) {
        outError = QStringLiteral("invalid offer size");
        return false;
    }

    const QString downloadUrl = obj.value(QStringLiteral("download_url")).toString();
    if (!downloadUrl.isEmpty() && downloadUrl != kDownloadPathPrefix + id) {
        outError = QStringLiteral("unexpected download_url");
        return false;
    }

    outOffer.id = id;
    outOffer.name = obj.value(QStringLiteral("name")).toString();
    outOffer.size = static_cast<qint64>(size);
    return true;
}

bool FileOfferReceiver::parseMultiFileOffer(const QJsonObject& obj, FileOffer& outOffer,
                                            QString& outError)
{
    const QString id = obj.value(QStringLiteral("id")).toString();
    if (!isOfferId(id)) {
        outError = QStringLiteral("invalid offer id");
        return false;
    }

    const QJsonValue filesValue = obj.value(QStringLiteral("files"));
    if (!filesValue.isArray() || filesValue.toArray().isEmpty()) {
        outError = QStringLiteral("offer has no files");
        return false;
    }

    QList<FileOfferEntry> entries;
    qint64 total = 0;
    for (const QJsonValue& value : filesValue.toArray()) {
        if (!value.isObject()) {
            outError = QStringLiteral("bad file entry");
            return false;
        }
        const QJsonObject entry = value.toObject();
        FileOfferEntry e;
        e.path = entry.value(QStringLiteral("path")).toString();
        const double size = entry.value(QStringLiteral("size")).toDouble(-1);
        if (e.path.isEmpty() || !std::isfinite(size) || size < 0 || std::floor(size) != size ||
            size > static_cast<double>(MAX_FILE_BYTES)) {
            outError = QStringLiteral("bad file entry");
            return false;
        }
        e.size = static_cast<qint64>(size);
        e.dir = entry.value(QStringLiteral("dir")).toBool(false);
        entries.append(e);
        total += e.size;
    }

    const QJsonValue totalValue = obj.value(QStringLiteral("total_size"));
    if (totalValue.isDouble()) {
        const double declared = totalValue.toDouble(-1);
        if (std::isfinite(declared) && declared >= 0 && std::floor(declared) == declared &&
            static_cast<qint64>(declared) != total) {
            outError = QStringLiteral("offer total_size mismatch");
            return false;
        }
    }

    outOffer.id = id;
    outOffer.entries = entries;
    outOffer.size = total;
    outOffer.name = entries.size() == 1 ? entries.first().path.section(QLatin1Char('/'), -1)
                                        : QStringLiteral("%1 files").arg(entries.size());
    return true;
}

QString FileOfferReceiver::sanitizeFileName(const QString& name)
{
    QString out = name;
    out.replace(QLatin1Char('\\'), QLatin1Char('/'));
    out = out.section(QLatin1Char('/'), -1);
    for (QChar& c : out) {
        if (isForbiddenFileNameChar(c)) {
            c = QLatin1Char('_');
        }
    }
    out = out.trimmed();
    chopTrailingDotsAndSpaces(out);
    if (out.isEmpty()) {
        return QStringLiteral("download");
    }

    if (isReservedDeviceName(out)) {
        out.prepend(QLatin1Char('_'));
    }

    if (out.size() > MAX_FILE_NAME_CHARS) {
        const int dot = out.lastIndexOf(QLatin1Char('.'));
        QString suffix = (dot > 0 && out.size() - dot <= 16) ? out.mid(dot) : QString();
        QString stem = out.left(MAX_FILE_NAME_CHARS - suffix.size());
        chopTrailingDotsAndSpaces(stem);
        out = stem.isEmpty() ? QStringLiteral("download") + suffix : stem + suffix;
    }
    return out;
}

QString FileOfferReceiver::uniqueTargetPath(const QString& directory, const QString& fileName)
{
    const QDir dir(directory);
    const QFileInfo info(fileName);
    QString stem = info.completeBaseName();
    QString suffix = info.suffix();
    if (stem.isEmpty()) {
        stem = fileName;
        suffix.clear();
    }

    for (int i = 0; i < 10000; ++i) {
        QString candidate = fileName;
        if (i > 0) {
            candidate = suffix.isEmpty()
                            ? QStringLiteral("%1 (%2)").arg(stem).arg(i)
                            : QStringLiteral("%1 (%2).%3").arg(stem).arg(i).arg(suffix);
        }
        const QString path = dir.filePath(candidate);
        if (!QFileInfo::exists(path) && !QFileInfo::exists(path + QStringLiteral(".part"))) {
            return path;
        }
    }
    return QString();
}

bool FileOfferReceiver::markFromInternet(const QString& path)
{
#if defined(Q_OS_WIN)
    QFile zone(path + QStringLiteral(":Zone.Identifier"));
    if (!zone.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        return false;
    }
    const QByteArray data("[ZoneTransfer]\r\nZoneId=3\r\n");
    return zone.write(data) == data.size();
#elif defined(Q_OS_MACOS)
    const QByteArray value =
        QStringLiteral("0081;%1;Moonlight;")
            .arg(static_cast<qulonglong>(std::time(nullptr)), 8, 16, QLatin1Char('0'))
            .toUtf8();
    return setxattr(QFile::encodeName(path).constData(), "com.apple.quarantine", value.constData(),
                    static_cast<size_t>(value.size()), 0, 0) == 0;
#else
    Q_UNUSED(path);
    return true;
#endif
}

int FileOfferReceiver::activeTransfers() const
{
    return m_Transfers.size();
}

void FileOfferReceiver::handleOffer(const QByteArray& payload)
{
    FileOffer offer;
    QString error;
    if (!parseOffer(payload, offer, error)) {
        ClipboardLog::warn("FileOfferReceiver: dropping host file offer (%s)",
                           error.toUtf8().constData());
        return;
    }
    // Hosts may repeat an offer; each id is saved at most once per session.
    if (m_SeenOfferIds.contains(offer.id)) {
        return;
    }
    m_SeenOfferIds.insert(offer.id);

    if (!offer.entries.isEmpty()) {
        startOfferDownloads(offer);
        return;
    }

    PendingEntry item;
    item.offerId = offer.id;
    item.name = sanitizeFileName(offer.name);
    item.size = offer.size;
    item.index = -1;
    m_Pending.append(item);
    ClipboardLog::info("FileOfferReceiver: offer %s (%lld bytes) queued",
                       item.name.toUtf8().constData(), static_cast<long long>(item.size));
    pumpQueue();
}

void FileOfferReceiver::startOfferDownloads(const FileOffer& offer)
{
    // A v2 offer is a list of entries; directories are created but not fetched.
    const QString root = downloadDirectory();
    int queued = 0;
    for (int index = 0; index < offer.entries.size(); ++index) {
        const FileOfferEntry& entry = offer.entries.at(index);
        if (entry.dir) {
            QDir().mkpath(QDir(root).filePath(entry.path));
            continue;
        }
        PendingEntry item;
        item.offerId = offer.id;
        item.name = entry.path;
        item.size = entry.size;
        item.index = index;
        m_Pending.append(item);
        ++queued;
    }
    ClipboardLog::info("FileOfferReceiver: host offered %d entr%s (%lld bytes), %d queued",
                       static_cast<int>(offer.entries.size()),
                       offer.entries.size() == 1 ? "y" : "ies", static_cast<long long>(offer.size),
                       queued);
    pumpQueue();
}

void FileOfferReceiver::pumpQueue()
{
    while (!m_Pending.isEmpty() && m_Transfers.size() < MAX_ACTIVE_TRANSFERS) {
        const PendingEntry item = m_Pending.takeFirst();

        FileOffer entryOffer;
        entryOffer.id = item.offerId;
        entryOffer.size = item.size;
        entryOffer.name = item.name;

        // The relative path carries the folder layout of a multi-file offer.
        const QString relative = item.name;
        const QString directory =
            QDir(downloadDirectory()).filePath(QFileInfo(relative).path()).trimmed();
        const QString baseName = QFileInfo(relative).fileName();
        if (!QDir().mkpath(directory.isEmpty() ? downloadDirectory() : directory)) {
            fail(entryOffer,
                 QStringLiteral("cannot create %1").arg(QDir::toNativeSeparators(directory)));
            continue;
        }

        const QString safeName =
            sanitizeFileName(baseName.isEmpty() ? QStringLiteral("download") : baseName);
        entryOffer.name = safeName;

        QString finalPath = uniqueTargetPath(directory, safeName);
        if (finalPath.isEmpty()) {
            fail(entryOffer, QStringLiteral("no free file name"));
            continue;
        }

        QUrl url;
        if (!(item.index < 0 ? buildDownloadUrl(item.offerId, url)
                             : buildEntryUrl(item.offerId, item.index, url))) {
            fail(entryOffer, QStringLiteral("no host connection"));
            continue;
        }

        Transfer transfer;
        transfer.offer = entryOffer;
        transfer.finalPath = finalPath;
        transfer.partPath = finalPath + QStringLiteral(".part");
        transfer.file = new QFile(transfer.partPath);
        if (!transfer.file->open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
            const QString reason = transfer.file->errorString();
            delete transfer.file;
            fail(entryOffer, reason);
            continue;
        }

        QNetworkRequest request(url);
        request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                             QNetworkRequest::ManualRedirectPolicy);
        QSslConfiguration sslConfig(QSslConfiguration::defaultConfiguration());
        sslConfig.setLocalCertificate(m_HostContext.clientCertificate);
        sslConfig.setPrivateKey(m_HostContext.clientPrivateKey);
        request.setSslConfiguration(sslConfig);
        request.setTransferTimeout(m_IdleTimeoutMs);

        transfer.pending = item;
        QNetworkReply* reply = nam()->get(request);
        m_Transfers.insert(reply, transfer);
        connect(reply, &QNetworkReply::readyRead, this, [this, reply]() { onReadyRead(reply); });
        connect(reply, &QNetworkReply::finished, this, [this, reply]() { onFinished(reply); });

        ClipboardLog::info("FileOfferReceiver: receiving %s (%lld bytes)",
                           safeName.toUtf8().constData(), static_cast<long long>(entryOffer.size));
        emit transferStarted(entryOffer.id, safeName, entryOffer.size);
    }
}

bool FileOfferReceiver::buildEntryUrl(const QString& id, int index, QUrl& outUrl) const
{
    if (!buildDownloadUrl(id, outUrl)) {
        return false;
    }
    outUrl.setPath(outUrl.path() + QLatin1Char('/') + QString::number(index));
    return true;
}

QNetworkAccessManager* FileOfferReceiver::nam()
{
    if (m_Nam == nullptr) {
        m_Nam = new QNetworkAccessManager(this);
        PairedCertificate::enforce(m_Nam, this, m_HostContext.serverCertificate);
        connect(
            m_Nam, &QNetworkAccessManager::sslErrors, this,
            [this](QNetworkReply* reply, const QList<QSslError>& errors) {
                if (PairedCertificate::canIgnoreErrors(m_HostContext.serverCertificate, errors)) {
                    reply->ignoreSslErrors(errors);
                }
            });
    }
    return m_Nam;
}

bool FileOfferReceiver::buildDownloadUrl(const QString& id, QUrl& outUrl) const
{
    if (m_HostContext.address.isEmpty() || m_HostContext.httpsPort == 0 ||
        m_HostContext.serverCertificate.isNull()) {
        return false;
    }
    outUrl = QUrl();
    outUrl.setScheme(QStringLiteral("https"));
    outUrl.setHost(m_HostContext.address);
    outUrl.setPort(m_HostContext.httpsPort);
    outUrl.setPath(kDownloadPathPrefix + id);
    return outUrl.isValid();
}

void FileOfferReceiver::onReadyRead(QNetworkReply* reply)
{
    auto it = m_Transfers.find(reply);
    if (it == m_Transfers.end() || !it->failure.isEmpty()) {
        return;
    }

    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    if (status == 206) {
        // Partial content: the host honoured the Range header and the body
        // starts at the offset already on disk.
        it->serverSupportsRange = true;
    } else if (status == 200) {
        if (it->written > 0 && !it->serverSupportsRange) {
            // The host ignored Range and sent the file from byte zero. Rewind
            // rather than appending the head a second time.
            ClipboardLog::warn("FileOfferReceiver: host ignored Range; restarting %s",
                               it->offer.name.toUtf8().constData());
            if (!it->file->seek(0) || !it->file->resize(0)) {
                it->failure = it->file->errorString();
                reply->abort();
                return;
            }
            it->written = 0;
        }
    } else {
        it->failure = QStringLiteral("host answered HTTP %1").arg(status);
        reply->abort();
        return;
    }

    const QByteArray chunk = reply->readAll();
    if (it->written + chunk.size() > it->offer.size) {
        it->failure = QStringLiteral("host sent more data than offered");
        reply->abort();
        return;
    }
    if (it->file->write(chunk) != chunk.size()) {
        it->failure = it->file->errorString();
        reply->abort();
        return;
    }
    it->written += chunk.size();

    // A slow copy over a real link spends all its time here, so this is the one
    // place that can tell a waiting user it is still moving. Throttled: the
    // toast is a single line and re-showing it per read would cost more than it
    // tells. The final chunk always goes out so a completed transfer does not
    // stop at 99%.
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const bool complete = it->offer.size > 0 && it->written >= it->offer.size;
    if (it->offer.size > 0 && (complete || now - it->lastProgressMs >= 200)) {
        it->lastProgressMs = now;
        emit transferProgress(it->offer.id, it->offer.name, it->written, it->offer.size);
    }
}

bool FileOfferReceiver::isPaused(const QString& id) const
{
    for (auto it = m_Transfers.cbegin(); it != m_Transfers.cend(); ++it) {
        if (it->offer.id == id) {
            return it->paused;
        }
    }
    return false;
}

bool FileOfferReceiver::setPaused(const QString& id, bool paused)
{
    for (auto it = m_Transfers.begin(); it != m_Transfers.end(); ++it) {
        if (it->offer.id != id || it->paused == paused) {
            continue;
        }
        if (paused) {
            // Drop the socket but keep the .part file: the offset already
            // written is what the resume request asks the host to skip.
            it->paused = true;
            it->failure.clear();
            QNetworkReply* reply = it.key();
            // Detach before aborting so onFinished() does not treat an
            // intentional abort as a failed download and delete the partial.
            m_Transfers.erase(it);
            reply->disconnect(this);
            reply->abort();
            reply->deleteLater();
            ClipboardLog::info("FileOfferReceiver: paused %s at %lld bytes",
                               id.toUtf8().constData(), static_cast<long long>(it->written));
            return true;
        }

        // Resume: keep the transfer row, rebuild the request for the remainder.
        PendingEntry entry = it->pending;
        Transfer transfer = *it;
        transfer.paused = false;
        QNetworkReply* old = it.key();
        m_Transfers.erase(it);
        old->disconnect(this);
        old->abort();
        old->deleteLater();

        QUrl url;
        if (!(entry.index < 0 ? buildDownloadUrl(entry.offerId, url)
                              : buildEntryUrl(entry.offerId, entry.index, url))) {
            emit pauseRejected(id, tr("no host connection"));
            return false;
        }
        QNetworkRequest request(url);
        request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                             QNetworkRequest::ManualRedirectPolicy);
        if (transfer.written > 0) {
            // Ask for the remainder only. A host that ignores Range answers
            // 200 with the whole file, which onReadyRead() detects and rewinds.
            request.setRawHeader("Range",
                                 QStringLiteral("bytes=%1-").arg(transfer.written).toUtf8());
        }
        QSslConfiguration sslConfig(QSslConfiguration::defaultConfiguration());
        sslConfig.setLocalCertificate(m_HostContext.clientCertificate);
        sslConfig.setPrivateKey(m_HostContext.clientPrivateKey);
        request.setSslConfiguration(sslConfig);
        request.setTransferTimeout(m_IdleTimeoutMs);

        QNetworkReply* reply = nam()->get(request);
        m_Transfers.insert(reply, transfer);
        connect(reply, &QNetworkReply::readyRead, this, [this, reply]() { onReadyRead(reply); });
        connect(reply, &QNetworkReply::finished, this, [this, reply]() { onFinished(reply); });
        ClipboardLog::info("FileOfferReceiver: resumed %s from %lld bytes", id.toUtf8().constData(),
                           static_cast<long long>(transfer.written));
        return true;
    }
    return false;
}

void FileOfferReceiver::onFinished(QNetworkReply* reply)
{
    if (reply->bytesAvailable() > 0) {
        onReadyRead(reply);
    }
    auto it = m_Transfers.find(reply);
    if (it == m_Transfers.end()) {
        return;
    }
    Transfer transfer = *it;
    m_Transfers.erase(it);
    reply->deleteLater();

    QString failure = transfer.failure;
    if (failure.isEmpty() && reply->error() != QNetworkReply::NoError) {
        // An abort we issued for a pause never reaches here (setPaused detaches
        // first), so any error still standing is a real one.
        failure = reply->errorString();
    }
    if (failure.isEmpty() &&
        reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() != 200) {
        failure = QStringLiteral("host answered HTTP %1")
                      .arg(reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt());
    }
    if (failure.isEmpty() && transfer.written != transfer.offer.size) {
        failure = QStringLiteral("incomplete download (%1 of %2 bytes)")
                      .arg(transfer.written)
                      .arg(transfer.offer.size);
    }
    if (failure.isEmpty() && !transfer.file->flush()) {
        failure = transfer.file->errorString();
    }
    transfer.file->close();
    delete transfer.file;

    if (failure.isEmpty() && QFileInfo::exists(transfer.finalPath)) {
        // Something claimed the name while downloading; never overwrite it.
        transfer.finalPath = uniqueTargetPath(QFileInfo(transfer.finalPath).absolutePath(),
                                              QFileInfo(transfer.finalPath).fileName());
    }
    if (failure.isEmpty() &&
        (transfer.finalPath.isEmpty() || !QFile::rename(transfer.partPath, transfer.finalPath))) {
        failure = QStringLiteral("cannot finish writing the file");
    }
    if (!failure.isEmpty()) {
        QFile::remove(transfer.partPath);
        fail(transfer.offer, failure);
        pumpQueue();
        return;
    }

    if (!markFromInternet(transfer.finalPath)) {
        ClipboardLog::warn("FileOfferReceiver: could not mark %s as downloaded",
                           transfer.finalPath.toUtf8().constData());
    }
    ClipboardLog::info("FileOfferReceiver: saved %s (%lld bytes)",
                       transfer.finalPath.toUtf8().constData(),
                       static_cast<long long>(transfer.written));
    emit transferFinished(transfer.offer.id, transfer.offer.name, transfer.finalPath);
    pumpQueue();
}

void FileOfferReceiver::fail(const FileOffer& offer, const QString& error)
{
    ClipboardLog::warn("FileOfferReceiver: %s failed: %s", offer.name.toUtf8().constData(),
                       error.toUtf8().constData());
    emit transferFailed(offer.id, offer.name, error);
}
