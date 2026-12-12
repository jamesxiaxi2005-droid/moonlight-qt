#include "clipboardhelperthreading.h"
#include "streaming/clipboardsync.h"
#include "streaming/clipboardipc.h"
#include "streaming/fileofferreceiver.h"
#include "streaming/fileoffersender.h"
#include "streaming/filepullresponder.h"
#include "streaming/clipboardfilesreceiver.h"
#include "streaming/transferchunkdevice.h"
#include "streaming/transferthrottle.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QFileInfo>
#include <QStringList>
#include <QGuiApplication>
#include <QObject>
#include <QPointer>
#include <QSslCertificate>
#include <QSslKey>
#include <QThread>

#include <atomic>
#include <memory>
#include <condition_variable>
#include <cstdlib>
#include <cstdio>
#include <deque>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>

#ifdef Q_OS_MACOS
extern "C" void ClipboardHelperSetBackgroundActivationPolicy();
#endif

class StdinReaderThread : public QThread
{
    Q_OBJECT

signals:
    void lineReceived(QByteArray line);

protected:
    void run() override
    {
        std::string line;
        while (std::getline(std::cin, line)) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            emit lineReceived(QByteArray(line.data(), static_cast<int>(line.size())));
        }
        emit lineReceived(ClipboardIpc::encodeStop(0));
    }
};

// Single owner of stdout. Every protocol line goes through this thread so a
// wedged GUI thread (a clipboard write blocked on pasteboard contention)
// cannot stall host-bound traffic: outbound frames are enqueued from the
// snapshot thread directly, never crossing the GUI event loop. The queue is
// bounded by total bytes, symmetric with the session's stdin backlog cap.
class ProtocolWriter
{
public:
    explicit ProtocolWriter()
    {
        m_Thread = std::thread([this] { run(); });
    }
    ~ProtocolWriter() { stopAndDrain(); }

    // Thread-safe. Returns false when the line was dropped: the backlog cap
    // was hit, or the writer already failed (queued lines would never be
    // flushed, so callers must not count on delivery).
    bool write(QByteArray line)
    {
        line += '\n';
        bool ok = true;
        {
            std::unique_lock<std::mutex> lock(m_Mutex);
            if (m_Failed) {
                ok = false;
            } else if (m_TotalBytes + line.size() > MAX_PENDING_BYTES) {
                m_Failed = true;
                ok = false;
            } else {
                m_Queue.push_back(std::move(line));
                m_TotalBytes += m_Queue.back().size();
            }
        }
        m_Condition.notify_one();
        return ok;
    }

    bool failed() const { return m_Failed; }

    void stopAndDrain()
    {
        {
            std::lock_guard<std::mutex> lock(m_Mutex);
            if (m_Stopping) {
                return;
            }
            m_Stopping = true;
        }
        m_Condition.notify_all();
        if (m_Thread.joinable()) {
            m_Thread.join();
        }
    }

private:
    static constexpr size_t MAX_PENDING_BYTES = 4 * 1024 * 1024;

    void run()
    {
        for (;;) {
            QByteArray line;
            {
                std::unique_lock<std::mutex> lock(m_Mutex);
                m_Condition.wait(lock, [this] { return m_Stopping || !m_Queue.empty(); });
                if (!m_Queue.empty()) {
                    line = std::move(m_Queue.front());
                    m_Queue.pop_front();
                    m_TotalBytes -= line.size();
                } else if (m_Stopping) {
                    return;
                }
            }
            size_t written = fwrite(line.constData(), 1, static_cast<size_t>(line.size()), stdout);
            // One flush, checked: a first unchecked flush could discard the
            // buffered line while a second flush reports success (UCRT clears
            // the buffer even when the underlying write failed).
            const bool flushed = fflush(stdout) == 0;
            if (written != static_cast<size_t>(line.size()) || !flushed) {
                // Reader is gone; nothing else can be delivered.
                m_Failed = true;
                QCoreApplication::quit();
                return;
            }
        }
    }

    std::thread m_Thread;
    std::mutex m_Mutex;
    std::condition_variable m_Condition;
    std::deque<QByteArray> m_Queue;
    size_t m_TotalBytes = 0;
    bool m_Stopping = false;
    std::atomic<bool> m_Failed{ false };
};

class ClipboardHelperController : public QObject
{
    Q_OBJECT

public:
    explicit ClipboardHelperController(QObject* parent = nullptr)
        : QObject(parent)
    {
        // The engine's dedicated thread (macOS only; see
        // clipboardhelperthreading.h). There the GUI main thread keeps only
        // the event loop and never touches the clipboard.
        m_WorkerThread = new QThread(this);
        m_WorkerThread->setObjectName("clipboard-engine");
        m_WorkerThread->start();
    }
    ~ClipboardHelperController() override
    {
        m_WorkerThread->quit();
        m_WorkerThread->wait(2000);
    }

    QThread* workerThread() const { return m_WorkerThread; }

    void setWriter(ProtocolWriter* writer) { m_Writer = writer; }

public slots:
    void handleLine(const QByteArray& line)
    {
        ClipboardIpc::Message message;
        QString error;
        if (!ClipboardIpc::decodeLine(line, message, error)) {
            writeProtocolLine(ClipboardIpc::encodeError(0, QStringLiteral("bad-message"), error));
            return;
        }

        if (message.type == ClipboardIpc::MessageType::Stop) {
            QCoreApplication::quit();
            return;
        }
        if (message.type == ClipboardIpc::MessageType::Ping) {
            writeProtocolLine(ClipboardIpc::encodePong(message.sequence));
            return;
        }

        if (message.type == ClipboardIpc::MessageType::Configure) {
            handleConfig(message.sequence, message.config);
            return;
        }

        if (message.type == ClipboardIpc::MessageType::UploadFiles) {
            if (m_OfferSender == nullptr) {
                writeProtocolLine(
                    ClipboardIpc::encodeError(message.sequence, QStringLiteral("not-ready"),
                                              QStringLiteral("clipboard sync is not configured")));
                return;
            }
            // Drops and copies take the same route: offer the metadata, let the
            // host pull the bytes when it pastes.
            m_OfferSender->offer(message.upload.paths);
            return;
        }

        if (message.type == ClipboardIpc::MessageType::CancelTransfers) {
            // Nothing is uploaded up front any more: an offer is metadata only
            // and each chunk is answered on demand, so there is nothing to
            // cancel here. The host drops the offer when its TTL expires.
            return;
        }

        if (message.type == ClipboardIpc::MessageType::PauseTransfer) {
            if (m_FileOffers == nullptr) {
                writeProtocolLine(
                    ClipboardIpc::encodeError(message.sequence, QStringLiteral("not-ready"),
                                              QStringLiteral("clipboard sync is not configured")));
                return;
            }
            // Pausing keeps the .part file; resuming asks the host for the
            // remainder with a Range header. The receiver reports a pause it
            // could not apply rather than letting the row claim it worked.
            const bool paused = message.transfer.state == ClipboardIpc::TransferState::Started;
            // Download rows pause their own reply; upload rows have no single
            // reply to hold, so they pause the throttle every chunk answer
            // reads through. One id that matches neither is a real rejection.
            const bool isDownload = m_FileOffers->setPaused(message.transfer.id, paused);
            if (!isDownload) {
                if (!m_UploadThrottle) {
                    writeProtocolLine(ClipboardIpc::encodeError(
                        message.sequence, QStringLiteral("pause-rejected"),
                        QStringLiteral("upload throttle is not running")));
                } else {
                    m_UploadThrottle->setPaused(paused);
                }
            }
            return;
        }

        if (message.type == ClipboardIpc::MessageType::HostFrame) {
            if (m_ClipboardEngine == nullptr) {
                writeProtocolLine(ClipboardIpc::encodeError(message.sequence,
                                                            QStringLiteral("not-ready"),
                                                            QStringLiteral("clipboard sync is not configured")));
                return;
            }
            m_ClipboardEngine->handleIncomingFrame(message.frame.constData(), message.frame.size());
            return;
        }

        writeProtocolLine(ClipboardIpc::encodeError(message.sequence,
                                                    QStringLiteral("unexpected-message"),
                                                    QStringLiteral("message type is not valid for helper input")));
    }

private:
    void handleConfig(quint32 sequence, const ClipboardIpc::HostConfig& config)
    {
        if (config.address.isEmpty() || config.httpsPort == 0 ||
                config.serverCertPem.isEmpty() ||
                config.clientCertPem.isEmpty() ||
                config.clientKeyPem.isEmpty()) {
            writeProtocolLine(ClipboardIpc::encodeError(sequence,
                                                        QStringLiteral("bad-config"),
                                                        QStringLiteral("missing host address, port, or certificate data")));
            return;
        }

        ClipboardSyncHostContext context;
        context.address = config.address;
        context.httpsPort = config.httpsPort;
        context.serverCertificate = QSslCertificate(config.serverCertPem);
        context.clientCertificate = QSslCertificate(config.clientCertPem);
        context.clientPrivateKey = QSslKey(config.clientKeyPem, QSsl::Rsa);
        if (context.serverCertificate.isNull() ||
                context.clientCertificate.isNull() ||
                context.clientPrivateKey.isNull()) {
            writeProtocolLine(ClipboardIpc::encodeError(sequence,
                                                        QStringLiteral("bad-config"),
                                                        QStringLiteral("certificate or private key data is unreadable")));
            return;
        }

        ClipboardSyncPolicy policy;
        policy.text = config.policy.text;
        policy.images = config.policy.images;
        policy.fileOffers = config.policy.fileOffers;
        policy.files = config.policy.files;

        if (m_ClipboardEngine == nullptr) {
            // On macOS the engine lives on its own thread for its whole life:
            // inbound clipboard writes happen there, so pasteboard contention
            // can never wedge the GUI thread. Elsewhere Qt's clipboard only
            // works on the GUI thread (see clipboardhelperthreading.h).
            auto* engine = new ClipboardSync(context);
            engine->setPolicy(policy);
            if (ClipboardHelperThreading::engineUsesWorkerThread()) {
                adoptEngine(engine, m_WorkerThread);
                connect(m_WorkerThread, &QThread::finished, engine, &QObject::deleteLater);
            } else {
                // Windows/Linux: Qt's clipboard only works on the GUI thread.
                engine->setParent(this);
                m_ClipboardEngine = engine;
            }
            // Outbound frames are produced on the engine thread and enqueued
            // onto the writer directly (the writer owns stdout).
            connect(engine, &ClipboardSync::outboundFrame, this,
                    &ClipboardHelperController::sendLocalFrame, Qt::DirectConnection);
            // File transfers stay on the GUI thread, so a clipboard write blocked
            // on the engine thread can't stall a download. Offers are decoded on
            // the engine thread and queued here.
            m_FileOffers = new FileOfferReceiver(context, this);
            // Host pastes a file this client offered: Sunshine asks for one
            // chunk at a time over the control stream and waits for the bytes
            // on the paired HTTPS connection.
            m_PullResponder = new FilePullResponder(context, this);
            // The transfer window's Pause button drives this throttle: zero it
            // and every in-flight chunk answer stops handing over bytes while
            // keeping its request open, which is what the host sees as a slow
            // client rather than a failed one.
            // Owned by the controller; the responder only borrows the pointer.
            m_UploadThrottle = std::make_unique<TransferThrottle>(0);
            m_PullResponder->setThrottle(m_UploadThrottle.get());
            connect(engine, &ClipboardSync::filePullRequested, m_PullResponder,
                    &FilePullResponder::handleRequest, Qt::QueuedConnection);
            // Every answered chunk is bytes the host actually received, so this
            // is the only honest source of upload progress: the client never
            // uploads up front, it answers on demand.
            connect(m_PullResponder, &FilePullResponder::chunkSent, this,
                    [this](QString, qint64 bytes) {
                        if (m_UploadOfferId.isEmpty()) {
                            return;
                        }
                        m_UploadSent += bytes;
                        ClipboardIpc::TransferEvent event;
                        event.direction = ClipboardIpc::TransferDirection::Upload;
                        event.id = m_UploadOfferId;
                        event.name = m_UploadNames.value(0);
                        event.count = m_UploadNames.size();
                        event.bytes = m_UploadSent;
                        event.size = m_UploadTotal;
                        const bool done = m_UploadTotal > 0 && m_UploadSent >= m_UploadTotal;
                        event.state = done ? ClipboardIpc::TransferState::Finished
                                           : ClipboardIpc::TransferState::Progress;
                        writeProtocolLine(
                            ClipboardIpc::encodeTransferEvent(m_NextSequence++, event));
                        if (done) {
                            m_UploadOfferId.clear();
                            m_UploadTotal = 0;
                            m_UploadSent = 0;
                            m_UploadNames.clear();
                        }
                    });
            // Copies become a metadata-only offer; the host pulls the bytes
            // when something pastes them.
            m_OfferSender = new FileOfferSender(this);
            connect(m_OfferSender, &FileOfferSender::offerReady, this,
                    [this](QByteArray payload, QString offerId, QStringList localPaths) {
                        m_PullResponder->setOfferedFiles(offerId, localPaths);
                        postToEngine([engine = m_ClipboardEngine, payload] {
                            if (engine != nullptr) {
                                engine->sendFileList(payload);
                            }
                        });
                        // The offer is metadata only: the host fetches bytes when
                        // something pastes it. Announce the offer so the transfer
                        // window has a row at all, and remember how much is owed
                        // so chunkSent() can turn those answers into progress.
                        qint64 total = 0;
                        QStringList names;
                        for (const QString& path : localPaths) {
                            const QFileInfo info(path);
                            total += info.size();
                            names.append(info.fileName());
                        }
                        m_UploadOfferId = offerId;
                        m_UploadTotal = total;
                        m_UploadSent = 0;
                        m_UploadNames = names;
                        ClipboardIpc::TransferEvent event;
                        event.state = ClipboardIpc::TransferState::Started;
                        event.direction = ClipboardIpc::TransferDirection::Upload;
                        event.id = offerId;
                        event.name = names.value(0);
                        event.count = names.size();
                        event.size = total;
                        writeProtocolLine(
                            ClipboardIpc::encodeTransferEvent(m_NextSequence++, event));
                    });
            connect(m_OfferSender, &FileOfferSender::failed, this, [this](QString error) {
                sendCopiedFilesEvent(ClipboardIpc::TransferState::Failed, 0, error);
            });
            // File copy/paste. Copies are detected on the engine thread and
            // uploaded from here; host file lists download here and are applied
            // back on the engine thread, which owns the clipboard.
            connect(
                engine, &ClipboardSync::localFilesCopied, this,
                [this](QStringList paths) { m_OfferSender->offer(paths); }, Qt::QueuedConnection);
            m_FilesReceiver = new ClipboardFilesReceiver(context, this);
            connect(
                engine, &ClipboardSync::fileListReceived, this,
                [this](QByteArray payload, quint64 revision) {
                    // A clipboard change after this revision beats the download.
                    m_FilesRevision = revision;
                    m_FilesReceiver->handleFileList(payload);
                },
                Qt::QueuedConnection);
            connect(m_FilesReceiver, &ClipboardFilesReceiver::filesReady, this,
                    [this](QList<QUrl> urls) {
                        postToEngine(
                            [this, engine = m_ClipboardEngine, urls, revision = m_FilesRevision] {
                                if (engine->applyLocalFiles(urls, revision)) {
                                    sendCopiedFilesEvent(ClipboardIpc::TransferState::Finished,
                                                         urls.size());
                                }
                            });
                    });
            connect(m_FilesReceiver, &ClipboardFilesReceiver::failed, this, [this](QString error) {
                sendCopiedFilesEvent(ClipboardIpc::TransferState::Failed, 0, error);
            });
            connect(engine, &ClipboardSync::fileOfferReceived, m_FileOffers,
                    &FileOfferReceiver::handleOffer, Qt::QueuedConnection);
            connect(m_FileOffers, &FileOfferReceiver::transferStarted, this,
                    [this](QString id, QString name, qint64 size) {
                        sendTransferEvent(ClipboardIpc::TransferState::Started, id, name, size);
                    });
            connect(m_FileOffers, &FileOfferReceiver::transferProgress, this,
                    [this](QString id, QString name, qint64 written, qint64 total) {
                        // The main process turns this into a percentage; it needs
                        // both numbers, which sendTransferEvent does not carry.
                        ClipboardIpc::TransferEvent event;
                        event.state = ClipboardIpc::TransferState::Progress;
                        event.direction = ClipboardIpc::TransferDirection::Download;
                        event.id = id;
                        event.name = name;
                        event.bytes = written;
                        event.size = total;
                        writeProtocolLine(
                            ClipboardIpc::encodeTransferEvent(m_NextSequence++, event));
                    });
            connect(m_FileOffers, &FileOfferReceiver::transferFinished, this,
                    [this](QString id, QString name, QString path) {
                        sendTransferEvent(ClipboardIpc::TransferState::Finished, id, name, -1,
                                          path);
                    });
            connect(m_FileOffers, &FileOfferReceiver::transferFailed, this,
                    [this](QString id, QString name, QString error) {
                        sendTransferEvent(ClipboardIpc::TransferState::Failed, id, name, -1,
                                          QString(), error);
                    });
            connect(m_FileOffers, &FileOfferReceiver::pauseRejected, this,
                    [this](QString id, QString reason) {
                        // Surface it as a failure of that row: a pause the
                        // receiver refused must not look applied.
                        sendTransferEvent(ClipboardIpc::TransferState::Failed, id, QString(), -1,
                                          QString(), reason);
                    });
            postToEngine([engine] { engine->start(); });
        }
        else {
            postToEngine([engine = m_ClipboardEngine, policy, context] {
                engine->setPolicy(policy);
                engine->setHostContext(context);
            });
            m_FileOffers->setHostContext(context);
            m_FilesReceiver->setHostContext(context);
        }

        writeProtocolLine(ClipboardIpc::encodeReady(sequence));
    }

    void sendLocalFrame(const QByteArray& frame)
    {
        writeProtocolLine(ClipboardIpc::encodeLocalFrame(m_NextSequence++, frame));
    }

    // Host -> client file copy; the main process shows it as a paste notice.
    // Thread-safe (writer + atomic sequence): also called on the engine thread.
    void sendCopiedFilesEvent(ClipboardIpc::TransferState state, int count,
                              const QString& error = QString())
    {
        ClipboardIpc::TransferEvent event;
        event.state = state;
        event.direction = ClipboardIpc::TransferDirection::Download;
        event.id = QLatin1String(ClipboardIpc::COPIED_FILES_ID);
        event.count = count;
        event.error = error;
        writeProtocolLine(ClipboardIpc::encodeTransferEvent(m_NextSequence++, event));
    }

    void sendTransferEvent(ClipboardIpc::TransferState state, const QString& id,
                           const QString& name, qint64 size, const QString& path = QString(),
                           const QString& error = QString())
    {
        ClipboardIpc::TransferEvent event;
        event.state = state;
        event.id = id;
        event.name = name;
        event.size = size;
        event.path = path;
        event.error = error;
        writeProtocolLine(ClipboardIpc::encodeTransferEvent(m_NextSequence++, event));
    }

    void writeProtocolLine(const QByteArray& line)
    {
        if (m_Writer != nullptr && !m_Writer->write(line)) {
            QCoreApplication::quit();
        }
    }

    // Move the engine onto its own thread (no parent, or moveToThread
    // refuses). All engine methods are then invoked through queued functors
    // targeting the engine, so they execute on that thread — including the
    // clipboard writes whose blocking is what this refactor defends against.
    void adoptEngine(ClipboardSync* engine, QThread* worker)
    {
        engine->moveToThread(worker);
        m_ClipboardEngine = engine;
    }

    template <typename Fn> void postToEngine(Fn&& fn)
    {
        if (m_ClipboardEngine == nullptr) {
            return;
        }
        QMetaObject::invokeMethod(
            m_ClipboardEngine,
            [engine = QPointer<ClipboardSync>(m_ClipboardEngine),
             fn = std::forward<Fn>(fn)]() mutable {
                if (engine != nullptr) {
                    fn();
                }
            },
            Qt::QueuedConnection);
    }

    ProtocolWriter* m_Writer = nullptr;
    QThread* m_WorkerThread = nullptr;
    ClipboardSync* m_ClipboardEngine = nullptr;
    FileOfferReceiver* m_FileOffers = nullptr;
    FilePullResponder* m_PullResponder = nullptr;
    std::unique_ptr<TransferThrottle> m_UploadThrottle;
    // The offer currently being drained, and how far along it is. The host
    // pulls chunk by chunk, so progress can only be counted as answers land.
    QString m_UploadOfferId;
    QStringList m_UploadNames;
    qint64 m_UploadTotal = 0;
    qint64 m_UploadSent = 0;
    FileOfferSender* m_OfferSender = nullptr;
    ClipboardFilesReceiver* m_FilesReceiver = nullptr;
    quint64 m_FilesRevision = 0;
    // Touched from snapshot threads (inline frames) and the GUI thread (REF
    // callbacks and file transfer events), so the increment must be atomic.
    std::atomic<quint32> m_NextSequence{ 1 };
};

int main(int argc, char* argv[])
{
    QGuiApplication app(argc, argv);
#ifdef Q_OS_MACOS
    ClipboardHelperSetBackgroundActivationPolicy();
#endif
    QCoreApplication::setApplicationName(QStringLiteral("Moonlight Clipboard Helper"));
    QCoreApplication::setOrganizationName(QStringLiteral("Moonlight Game Streaming Project"));

    ProtocolWriter writer;
    ClipboardHelperController controller;
    controller.setWriter(&writer);
    StdinReaderThread stdinThread;
    // Bound the reader to one GUI delivery at a time. Otherwise a blocked
    // clipboard provider lets the worker enqueue an unbounded number of frames.
    QObject::connect(&stdinThread, &StdinReaderThread::lineReceived, &controller,
                     &ClipboardHelperController::handleLine, Qt::BlockingQueuedConnection);

    stdinThread.start();
    int rc = app.exec();
    // Flush any protocol lines still queued, stop the writer, then wind the
    // engine thread down (the queued engine stop is best-effort at exit).
    writer.stopAndDrain();
    if (controller.workerThread() != nullptr) {
        controller.workerThread()->quit();
        if (!controller.workerThread()->wait(2000)) {
            // The engine thread is stuck in a clipboard call (the stalled-
            // pasteboard case). Unwinding would destroy a running QThread
            // and abort via qFatal; exit immediately instead — the OS
            // reclaims the stuck thread and the writer has already drained.
            std::fflush(nullptr);
            std::exit(rc);
        }
    }
    if (!stdinThread.wait(1000)) {
        stdinThread.terminate();
        stdinThread.wait();
    }
    // A writer failure means protocol output was lost; surface it in the
    // exit status so the session log shows an abnormal helper termination.
    if (rc == 0 && writer.failed()) {
        rc = 3;
    }
    return rc;
}

#include "main.moc"
