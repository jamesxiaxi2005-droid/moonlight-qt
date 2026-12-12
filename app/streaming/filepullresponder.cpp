#include "filepullresponder.h"

#include "transferchunkdevice.h"

#include "backend/pairedcertificate.h"
#include "clipboardlogging.h"

#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QSslConfiguration>
#include <QUrl>

namespace {

const QString kChunkPathPrefix = QStringLiteral("/api/v1/file-transfer/chunk/");

bool isValidTicket(const QString& ticket)
{
    // Sunshine mints the ticket; it is opaque to us, but it always travels in
    // a URL path, so refuse anything that could change that path.
    if (ticket.isEmpty() || ticket.size() > 128) {
        return false;
    }
    for (const QChar c : ticket) {
        if (!(c.isLetterOrNumber() || c == QLatin1Char('-') || c == QLatin1Char('_'))) {
            return false;
        }
    }
    return true;
}

} // namespace

FilePullResponder::FilePullResponder(const ClipboardSyncHostContext& hostContext, QObject* parent)
    : QObject(parent), m_HostContext(hostContext)
{
}

FilePullResponder::~FilePullResponder()
{
    const auto replies = m_InFlight.keys();
    for (QNetworkReply* reply : replies) {
        disconnect(reply, nullptr, this, nullptr);
        reply->abort();
        reply->deleteLater();
    }
    m_InFlight.clear();
}

void FilePullResponder::setHostContext(const ClipboardSyncHostContext& hostContext)
{
    if (m_HostContext.address == hostContext.address &&
        m_HostContext.httpsPort == hostContext.httpsPort &&
        m_HostContext.serverCertificate == hostContext.serverCertificate &&
        m_HostContext.clientCertificate == hostContext.clientCertificate &&
        m_HostContext.clientPrivateKey == hostContext.clientPrivateKey) {
        return;
    }

    const auto replies = m_InFlight.keys();
    for (QNetworkReply* reply : replies) {
        reply->abort();
    }
    m_Offers.clear();
    m_HostContext = hostContext;
}

void FilePullResponder::setIdleTimeoutMs(int timeoutMs)
{
    m_IdleTimeoutMs = timeoutMs;
}

void FilePullResponder::setOfferedFiles(const QString& offerId, const QStringList& localPaths)
{
    if (offerId.isEmpty()) {
        return;
    }
    if (localPaths.isEmpty()) {
        m_Offers.remove(offerId);
        return;
    }
    m_Offers.insert(offerId, localPaths);
}

bool FilePullResponder::parseRequest(const QByteArray& payload, QString& outTicket,
                                     QString& outOfferId, int& outIndex, qint64& outOffset,
                                     qint64& outLength, QString& outError)
{
    QJsonParseError parseError{};
    const QJsonDocument doc = QJsonDocument::fromJson(payload, &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
        outError = QStringLiteral("bad JSON");
        return false;
    }

    const QJsonObject obj = doc.object();
    outTicket = obj.value(QStringLiteral("ticket")).toString();
    if (!isValidTicket(outTicket)) {
        outError = QStringLiteral("invalid ticket");
        return false;
    }

    outOfferId = obj.value(QStringLiteral("id")).toString();
    if (outOfferId.isEmpty()) {
        outError = QStringLiteral("missing offer id");
        return false;
    }

    const double index = obj.value(QStringLiteral("index")).toDouble(-1);
    const double offset = obj.value(QStringLiteral("offset")).toDouble(-1);
    const double length = obj.value(QStringLiteral("length")).toDouble(-1);
    if (!std::isfinite(index) || index < 0 || index > 1e6 || std::floor(index) != index ||
        !std::isfinite(offset) || offset < 0 || std::floor(offset) != offset ||
        !std::isfinite(length) || length <= 0 || length > double(MAX_CHUNK_BYTES)) {
        outError = QStringLiteral("bad chunk range");
        return false;
    }

    outIndex = int(index);
    outOffset = qint64(offset);
    outLength = qint64(length);
    return true;
}

void FilePullResponder::handleRequest(const QByteArray& payload)
{
    QString ticket, offerId, error;
    int index = 0;
    qint64 offset = 0, length = 0;
    if (!parseRequest(payload, ticket, offerId, index, offset, length, error)) {
        ClipboardLog::warn("FilePullResponder: dropping host chunk request (%s)",
                           error.toUtf8().constData());
        return;
    }

    const QStringList paths = m_Offers.value(offerId);
    if (paths.isEmpty()) {
        replyError(ticket, QStringLiteral("unknown offer"));
        return;
    }
    if (index < 0 || index >= paths.size()) {
        replyError(ticket, QStringLiteral("index out of range"));
        return;
    }

    const QString path = paths.at(index);
    // Heap-allocated because the request outlives this function; the device
    // takes ownership and releases it when the reply finishes.
    auto* file = new QFile(path);
    if (!file->open(QIODevice::ReadOnly)) {
        const QString reason = file->errorString();
        delete file;
        ClipboardLog::warn("FilePullResponder: cannot read '%s' (%s)", path.toUtf8().constData(),
                           reason.toUtf8().constData());
        replyError(ticket, QStringLiteral("unreadable"));
        return;
    }
    if (!file->seek(offset)) {
        delete file;
        replyError(ticket, QStringLiteral("bad offset"));
        return;
    }
    // Look before handing over: an empty range means the host asked past the
    // end, which Sunshine expects named rather than answered with zero bytes.
    if (length > 0 && file->atEnd()) {
        delete file;
        replyError(ticket, QStringLiteral("gone"));
        return;
    }
    file->seek(offset);

    QUrl url;
    if (!buildChunkUrl(ticket, url)) {
        replyError(ticket, QStringLiteral("no host connection"));
        return;
    }

    QNetworkRequest request(url);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::ManualRedirectPolicy);
    QSslConfiguration sslConfig(QSslConfiguration::defaultConfiguration());
    sslConfig.setLocalCertificate(m_HostContext.clientCertificate);
    sslConfig.setPrivateKey(m_HostContext.clientPrivateKey);
    request.setSslConfiguration(sslConfig);
    request.setTransferTimeout(m_IdleTimeoutMs);
    request.setHeader(QNetworkRequest::ContentTypeHeader,
                      QStringLiteral("application/octet-stream"));

    const qint64 sentBytes = length;
    // Hand Qt a device rather than a finished buffer. With a buffer Qt drains
    // the socket at its own pace and a pause has nothing to hold back; with a
    // device the pacing lives in TransferChunkDevice::readData(), where
    // returning 0 means "nothing yet" instead of "end of stream". That is what
    // makes pausing an upload real rather than a caption change.
    auto* source = new TransferChunkDevice(file, offset, length, this);
    source->setThrottle(m_Throttle);
    QNetworkReply* reply = nam()->post(request, source);
    connect(reply, &QNetworkReply::finished, source, &QObject::deleteLater);
    m_InFlight.insert(reply, ticket);
    connect(reply, &QNetworkReply::finished, this, [this, reply, sentBytes]() {
        const QString finishedTicket = m_InFlight.take(reply);
        reply->deleteLater();
        // A 4xx or 5xx arrives as a QNetworkReply error, so asking the reply for
        // its own error first would hide the host's word behind Qt's generic
        // text ("the server replied: ..."). An HTTP status means the request
        // completed and the status decides; only a reply with no status at all
        // failed at the transport level.
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (status == 0) {
            // No status line at all: the connection broke, TLS failed, or
            // something that is not HTTP answered. Qt's own text for these is
            // often just "Unknown error", which tells a user nothing, so say
            // what was actually missing and keep Qt's words as the detail.
            const QString detail = reply->errorString();
            const QString reason = detail.isEmpty()
                                       ? QStringLiteral("no HTTP status received")
                                       : QStringLiteral("no HTTP status received (%1)").arg(detail);
            ClipboardLog::warn("FilePullResponder: chunk %s failed: %s",
                               finishedTicket.toUtf8().constData(), reason.toUtf8().constData());
            emit chunkFailed(finishedTicket, reason);
            return;
        }
        // The host answers a good chunk with 204 No Content: it hands the bytes
        // to the waiting paste reader and closes this POST with an empty body
        // (file_transfer_pull.cpp, handle_chunk). Its failure vocabulary is a
        // closed enum carried in X-File-Transfer-Error, so an error header
        // means the chunk did not land and the word itself is the reason.
        const QByteArray errorHeader = reply->rawHeader(QByteArrayLiteral("X-File-Transfer-Error"));
        if (!errorHeader.isEmpty()) {
            const QString reason = QString::fromUtf8(errorHeader);
            ClipboardLog::warn("FilePullResponder: chunk %s failed: %s",
                               finishedTicket.toUtf8().constData(), reason.toUtf8().constData());
            emit chunkFailed(finishedTicket, reason);
            return;
        }
        // No error word: judge by status class instead of a whitelist. Anything
        // outside 2xx is still a failure this build does not name, and treating
        // it as success would hide a real one.
        if (status < 200 || status > 299) {
            // 4xx/5xx is the host saying no; 1xx/3xx means the request itself went
            // somewhere else. Both fail the chunk, but the two are different
            // problems, so the message says which one this was.
            const QString reason = status >= 400
                                       ? QStringLiteral("host answered HTTP %1").arg(status)
                                       : QStringLiteral("request went astray, HTTP %1").arg(status);
            ClipboardLog::warn("FilePullResponder: chunk %s failed: %s",
                               finishedTicket.toUtf8().constData(), reason.toUtf8().constData());
            emit chunkFailed(finishedTicket, reason);
            return;
        }
        emit chunkSent(finishedTicket, sentBytes);
    });

    ClipboardLog::info("FilePullResponder: sending %lld bytes of %s (offset %lld)",
                       static_cast<long long>(chunk.size()),
                       QFileInfo(path).fileName().toUtf8().constData(),
                       static_cast<long long>(offset));
}

void FilePullResponder::replyError(QString ticket, const QString& error)
{
    ClipboardLog::warn("FilePullResponder: chunk %s failed: %s", ticket.toUtf8().constData(),
                       error.toUtf8().constData());
    emit chunkFailed(ticket, error);

    QUrl url;
    if (!buildChunkUrl(ticket, url)) {
        return;
    }

    // Sunshine reads the error word from this header and turns the empty body
    // into a failed read on the host side.
    QNetworkRequest request(url);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::ManualRedirectPolicy);
    QSslConfiguration sslConfig(QSslConfiguration::defaultConfiguration());
    sslConfig.setLocalCertificate(m_HostContext.clientCertificate);
    sslConfig.setPrivateKey(m_HostContext.clientPrivateKey);
    request.setSslConfiguration(sslConfig);
    request.setTransferTimeout(m_IdleTimeoutMs);
    request.setRawHeader("X-File-Transfer-Error", error.toUtf8());

    QNetworkReply* reply = nam()->post(request, QByteArray());
    m_InFlight.insert(reply, ticket);
    connect(reply, &QNetworkReply::finished, reply, &QNetworkReply::deleteLater);
    connect(reply, &QNetworkReply::finished, this, [this, reply]() { m_InFlight.remove(reply); });
}

QNetworkAccessManager* FilePullResponder::nam()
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

bool FilePullResponder::buildChunkUrl(const QString& ticket, QUrl& outUrl) const
{
    if (m_HostContext.address.isEmpty() || m_HostContext.httpsPort == 0 ||
        m_HostContext.serverCertificate.isNull()) {
        return false;
    }
    outUrl = QUrl();
    outUrl.setScheme(QStringLiteral("https"));
    outUrl.setHost(m_HostContext.address);
    outUrl.setPort(m_HostContext.httpsPort);
    outUrl.setPath(kChunkPathPrefix + ticket);
    return outUrl.isValid();
}
