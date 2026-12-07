#include "streaming/clipboardsync.h"
#include "streaming/filepullresponder.h"

#include <QElapsedTimer>
#include <QPointer>
#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSslKey>
#include <QSslSocket>
#include <QTcpServer>
#include <QTemporaryDir>
#include <QTextStream>
#include <QThread>

#include <functional>

namespace {

bool check(bool value, const char* name, QTextStream& err)
{
    if (!value) {
        err << "FAIL: " << name << '\n';
        err.flush();
    }
    return value;
}

QByteArray fixtureBytes(const char* name)
{
    QFile file(QStringLiteral(":/clipboard-test/") + QString::fromLatin1(name));
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

bool waitUntil(const std::function<bool()>& condition)
{
    QElapsedTimer timer;
    timer.start();
    while (!condition() && timer.elapsed() < 5000) {
        QCoreApplication::processEvents();
        QThread::msleep(1);
    }
    return condition();
}

QByteArray pullJson(const QString& ticket, const QString& id, int index, qint64 offset,
                    qint64 length)
{
    QJsonObject obj{ { "ticket", ticket },
                     { "id", id },
                     { "index", index },
                     { "offset", double(offset) },
                     { "length", double(length) } };
    return QJsonDocument(obj).toJson(QJsonDocument::Compact);
}

// Records the POST the client makes, with the body it answered.
class ChunkServer : public QTcpServer
{
public:
    QSslCertificate certificate{ fixtureBytes("server.pem") };
    QSslKey key{ fixtureBytes("server-key.pem"), QSsl::Rsa };
    QList<QByteArray> requests;
    QList<QByteArray> bodies;

    void respond(int index, int status = 200)
    {
        if (index >= sockets.size() || sockets[index].isNull())
            return;
        sockets[index]->write("HTTP/1.1 " + QByteArray::number(status) +
                              " OK\r\nContent-Length: 0\r\n\r\n");
        sockets[index]->flush();
    }

protected:
    void incomingConnection(qintptr descriptor) override
    {
        auto* socket = new QSslSocket(this);
        socket->setSocketDescriptor(descriptor);
        socket->setLocalCertificate(certificate);
        socket->setPrivateKey(key);
        socket->setPeerVerifyMode(QSslSocket::VerifyNone);
        auto buffer = std::make_shared<QByteArray>();
        connect(socket, &QSslSocket::readyRead, this, [this, socket, buffer]() {
            *buffer += socket->readAll();
            const int end = buffer->indexOf("\r\n\r\n");
            if (end < 0)
                return;
            const int lineEnd = buffer->indexOf("\r\n");
            requests.append(buffer->left(lineEnd));
            int contentLength = 0;
            for (const QByteArray& header : buffer->left(end).split('\n')) {
                if (header.toLower().startsWith("content-length:"))
                    contentLength = header.mid(15).trimmed().toInt();
            }
            if (buffer->size() < end + 4 + contentLength)
                return;
            bodies.append(buffer->mid(end + 4, contentLength));
            buffer->clear();
            if (!sockets.contains(socket))
                sockets.append(socket);
        });
        socket->startServerEncryption();
    }

public:
    QList<QPointer<QSslSocket>> sockets;
};

} // namespace

bool runFilePullTests(QTextStream& err)
{
    bool ok = true;
    const QString kId =
        QStringLiteral("0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");

    {
        QString ticket, offerId, error;
        int index = -1;
        qint64 offset = -1, length = -1;
        ok &= check(FilePullResponder::parseRequest(pullJson("abc123", kId, 2, 100, 4096), ticket,
                                                    offerId, index, offset, length, error) &&
                        ticket == "abc123" && offerId == kId && index == 2 && offset == 100 &&
                        length == 4096,
                    "chunk request parses", err);
        ok &= check(
            !FilePullResponder::parseRequest("{", ticket, offerId, index, offset, length, error),
            "bad JSON rejected", err);
        ok &= check(!FilePullResponder::parseRequest(pullJson("bad/ticket", kId, 0, 0, 1), ticket,
                                                     offerId, index, offset, length, error),
                    "path-like ticket rejected", err);
        ok &= check(!FilePullResponder::parseRequest(pullJson("t", kId, 0, 0, 0), ticket, offerId,
                                                     index, offset, length, error),
                    "zero length rejected", err);
        ok &= check(!FilePullResponder::parseRequest(
                        pullJson("t", kId, 0, 0, double(FilePullResponder::MAX_CHUNK_BYTES) + 1),
                        ticket, offerId, index, offset, length, error),
                    "oversize chunk rejected", err);
        ok &= check(!FilePullResponder::parseRequest(pullJson("t", kId, -1, 0, 1), ticket, offerId,
                                                     index, offset, length, error),
                    "negative index rejected", err);
    }

    ChunkServer server;
    if (!check(QSslSocket::supportsSsl() && !server.certificate.isNull() && !server.key.isNull() &&
                   server.listen(QHostAddress::LocalHost),
               "chunk TLS fixture starts", err))
        return false;

    ClipboardSyncHostContext host;
    host.address = QStringLiteral("127.0.0.1");
    host.httpsPort = server.serverPort();
    host.serverCertificate = server.certificate;

    {
        QTemporaryDir dir;
        const QString filePath = dir.filePath("payload.bin");
        QFile file(filePath);
        ok &= check(file.open(QIODevice::WriteOnly) && file.write("0123456789") == 10,
                    "fixture file written", err);
        file.close();

        FilePullResponder responder(host);
        responder.setOfferedFiles(kId, { filePath });
        QStringList sent, failed;
        QObject::connect(&responder, &FilePullResponder::chunkSent,
                         [&](QString t, qint64) { sent.append(t); });
        QObject::connect(&responder, &FilePullResponder::chunkFailed,
                         [&](QString t, QString) { failed.append(t); });

        responder.handleRequest(pullJson("ticket1", kId, 0, 2, 4));
        ok &= check(
            waitUntil([&] { return server.sockets.size() == 1; }) &&
                server.requests.value(0).startsWith("POST /api/v1/file-transfer/chunk/ticket1 "),
            "chunk posted to the ticket path", err);
        server.respond(0, 200);
        ok &= check(waitUntil([&] { return !sent.isEmpty(); }) && failed.isEmpty(),
                    "chunk answers succeed", err);
        ok &= check(server.bodies.value(0) == "2345", "chunk body is the requested slice", err);
    }

    {
        // Sunshine answers a good chunk with 204 No Content: it hands the bytes
        // to the waiting paste reader and closes this POST with an empty body.
        // Only 200 counted as success before, so every real chunk warned.
        QTemporaryDir dir;
        const QString filePath = dir.filePath("payload.bin");
        QFile file(filePath);
        ok &= check(file.open(QIODevice::WriteOnly) && file.write("0123456789") == 10,
                    "204 fixture file written", err);
        file.close();

        FilePullResponder responder(host);
        responder.setOfferedFiles(kId, { filePath });
        QStringList sent, failed;
        QObject::connect(&responder, &FilePullResponder::chunkSent,
                         [&](QString t, qint64) { sent.append(t); });
        QObject::connect(&responder, &FilePullResponder::chunkFailed,
                         [&](QString t, QString) { failed.append(t); });

        responder.handleRequest(pullJson("ticket204", kId, 0, 0, 4));
        ok &= check(waitUntil([&] { return !server.sockets.isEmpty(); }), "204 chunk posted", err);
        server.respond(0, 204);
        ok &= check(waitUntil([&] { return !sent.isEmpty() || !failed.isEmpty(); }) &&
                        failed.isEmpty(),
                    "HTTP 204 counts as the chunk being accepted", err);
    }

    {
        QTemporaryDir dir;
        FilePullResponder responder(host);
        // No file registered for this offer: the host must be told, not left waiting.
        QStringList failed;
        QObject::connect(&responder, &FilePullResponder::chunkFailed,
                         [&](QString, QString error) { failed.append(error); });
        responder.handleRequest(pullJson("ticket2", kId, 0, 0, 1));
        ok &= check(failed.value(0) == "unknown offer", "unknown offer reported", err);
    }

    return ok;
}
