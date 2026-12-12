#pragma once

#include "transferqueue.h"

#include <QStringList>
#include <QVector>
#include <QWidget>

class QLabel;
class QLineEdit;
class QListWidget;
class QProgressBar;
class QPushButton;
class QScrollArea;
class QVBoxLayout;

// The file transfer window opened from the overlay menu's "File Transfer" row.
//
// Layout follows the agreed design: local list on the left, remote list on the
// right, a narrow column of direction buttons between them, and the queue
// across the bottom. Both directions share one queue so a user who sends and
// receives at the same time still sees a single ordered list of work.
//
// The window owns no transport. It reports what the user asked for through
// signals; Session wires those to the clipboard helper, which is where the
// sockets, certificates and chunk protocol already live.
class TransferWindow : public QWidget
{
    Q_OBJECT

public:
    explicit TransferWindow(QWidget* parent = nullptr);
    ~TransferWindow() override;

    // Local directory currently listed. Empty resets to the home directory.
    void setLocalDirectory(const QString& path);
    QString localDirectory() const;

    // One row of the host pane. The window keeps the identity the transport
    // needs (mapping + path) alongside the label, because a filename alone
    // cannot be turned back into a request.
    //
    // The remote side is fixed to the host's shared folder: the protocol has no
    // arbitrary path browsing, so the window says so instead of pretending.
    struct RemoteEntry
    {
        QString name;
        QString mappingId;
        QString remotePath;
        qint64 size = -1;
        bool directory = false;
    };
    void setRemoteEntries(const QVector<RemoteEntry>& entries, const QString& status);
    void setRemoteBusy(bool busy);

    void setQueue(TransferQueue* queue);

    // Rate cap in bytes per second; 0 means unlimited.
    qint64 rateLimit() const { return m_RateLimit; }

    // Reflects the pause state the session actually applied, not just what was
    // clicked: a pause that the transport refused must not look applied.
    void setTransferPaused(const QString& id, bool paused);
    void showError(const QString& message);
    void showStatus(const QString& message);

    static QString formatBytes(qint64 bytes);
    static QString formatRate(double bytesPerSecond);
    static QString formatRemaining(qint64 seconds);

signals:
    void uploadRequested(const QStringList& localPaths);
    void downloadRequested(const QVector<RemoteEntry>& remoteEntries);
    void pauseRequested(const QString& id, bool paused);
    void cancelRequested(const QString& id);
    void rateLimitChanged(qint64 bytesPerSecond);
    void refreshRemoteRequested();
    void closeRequested();

protected:
    void closeEvent(QCloseEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;

private:
    void buildUi();
    void refreshLocalList();
    void refreshQueue();
    void updateActionState();
    QStringList selectedLocalPaths() const;
    QVector<RemoteEntry> selectedRemoteEntries() const;

    QLineEdit* m_LocalPath = nullptr;
    QListWidget* m_LocalList = nullptr;
    QListWidget* m_RemoteList = nullptr;
    QLabel* m_LocalSummary = nullptr;
    QLabel* m_RemoteSummary = nullptr;
    QLabel* m_RemoteStatus = nullptr;
    QPushButton* m_SendButton = nullptr;
    QPushButton* m_PullButton = nullptr;
    QPushButton* m_RefreshButton = nullptr;
    QPushButton* m_RateDown = nullptr;
    QPushButton* m_RateUp = nullptr;
    QLabel* m_RateLabel = nullptr;
    QLabel* m_QueueSummary = nullptr;
    QLabel* m_QueueTotals = nullptr;
    QScrollArea* m_QueueScroll = nullptr;
    QVBoxLayout* m_QueueLayout = nullptr;
    QLabel* m_Status = nullptr;

    TransferQueue* m_Queue = nullptr;
    QString m_LocalDirectory;
    QVector<RemoteEntry> m_RemoteEntries;
    QVector<QString> m_QueueRows; // item ids currently laid out, in order
    qint64 m_RateLimit = 0;
    bool m_RemoteBusy = false;
};
