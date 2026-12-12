#include "transferwindow.h"

#include <QCheckBox>
#include <QCloseEvent>
#include <QDir>
#include <QFileInfo>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollArea>
#include <QStandardPaths>
#include <QVBoxLayout>

namespace {

// Same palette as the overlay menu panel, so the window looks like part of the
// same product rather than a stock Qt dialog dropped on top of a stream.
const char* kStyleSheet = R"(
QWidget#transferRoot { background: #171A20; }
QLabel { color: #EEF0EC; }
QLabel#sectionLabel { color: #7E858E; font-size: 9px; letter-spacing: 1px; }
QLabel#pathLabel { color: #EEF0EC; font-family: Consolas, monospace; font-size: 11px; }
QLabel#dim { color: #7E858E; font-family: Consolas, monospace; font-size: 10px; }
QLabel#status { color: #AEB3AB; font-size: 10px; }
QLineEdit { background: #1F232B; border: 1px solid #3C434E; color: #EEF0EC;
            font-family: Consolas, monospace; font-size: 11px; padding: 3px 6px; }
QListWidget { background: #1A1E25; border: 1px solid #2B3038; color: #AEB3AB;
              font-size: 11px; outline: none; }
QListWidget::item { padding: 4px 6px; }
QListWidget::item:selected { background: #2639C5BB; color: #EEF0EC; }
QPushButton { background: transparent; border: 1px solid #3C434E; color: #AEB3AB;
              font-size: 10px; padding: 5px 12px; }
QPushButton:hover { border-color: #39C5BB; color: #39C5BB; }
QPushButton:disabled { border-color: #2B3038; color: #545B64; }
QPushButton#primary { border-color: #39C5BB; color: #39C5BB; background: #1A3735; }
QPushButton#primary:hover { background: #1E4240; }
QProgressBar { background: #2B3038; border: none; height: 5px; }
QProgressBar::chunk { background: #39C5BB; }
QScrollArea { border: none; background: #15181E; }
)";

QString directionGlyph(TransferItem::Direction direction)
{
    return direction == TransferItem::Direction::Upload ? QStringLiteral("↑") : QStringLiteral("↓");
}

QString stateText(const TransferItem& item)
{
    switch (item.state) {
    case TransferItem::State::Queued:
        return QObject::tr("Waiting");
    case TransferItem::State::Running:
        return QObject::tr("Transferring");
    case TransferItem::State::Paused:
        return QObject::tr("Paused");
    case TransferItem::State::Completed:
        return QObject::tr("Done");
    case TransferItem::State::Failed:
        return item.error.isEmpty() ? QObject::tr("Failed") : item.error;
    case TransferItem::State::Cancelled:
        return QObject::tr("Cancelled");
    }
    return QString();
}

} // namespace

TransferWindow::TransferWindow(QWidget* parent) : QWidget(parent, Qt::Window)
{
    setWindowTitle(tr("File Transfer"));
    setMinimumSize(900, 620);
    resize(1100, 700);
    buildUi();
    m_LocalDirectory = QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);
    if (m_LocalDirectory.isEmpty()) {
        m_LocalDirectory = QDir::homePath();
    }
    setLocalDirectory(m_LocalDirectory);
}

TransferWindow::~TransferWindow() = default;

void TransferWindow::buildUi()
{
    setStyleSheet(QString::fromLatin1(kStyleSheet));
    setObjectName(QStringLiteral("transferRoot"));

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    // Title row: colour bar, title, rate limit, close.
    auto* titleRow = new QHBoxLayout();
    titleRow->setContentsMargins(14, 10, 14, 10);
    titleRow->setSpacing(10);
    auto* bar = new QLabel(this);
    bar->setFixedSize(4, 22);
    bar->setStyleSheet(QStringLiteral("background: #39C5BB;"));
    titleRow->addWidget(bar);
    auto* title = new QLabel(tr("File Transfer"), this);
    title->setStyleSheet(QStringLiteral("font-size: 14px; font-weight: 600;"));
    titleRow->addWidget(title);
    titleRow->addStretch(1);

    auto* rateCaption = new QLabel(tr("Limit"), this);
    rateCaption->setObjectName(QStringLiteral("status"));
    titleRow->addWidget(rateCaption);
    m_RateDown = new QPushButton(QStringLiteral("-"), this);
    m_RateDown->setFixedWidth(24);
    m_RateUp = new QPushButton(QStringLiteral("+"), this);
    m_RateUp->setFixedWidth(24);
    m_RateLabel = new QLabel(this);
    m_RateLabel->setObjectName(QStringLiteral("dim"));
    m_RateLabel->setMinimumWidth(72);
    titleRow->addWidget(m_RateDown);
    titleRow->addWidget(m_RateLabel);
    titleRow->addWidget(m_RateUp);

    auto* closeButton = new QPushButton(QStringLiteral("✕"), this);
    closeButton->setFixedWidth(26);
    titleRow->addWidget(closeButton);
    root->addLayout(titleRow);

    auto* divider = new QFrame(this);
    divider->setFrameShape(QFrame::HLine);
    divider->setStyleSheet(QStringLiteral("color: #3C434E;"));
    root->addWidget(divider);

    // Middle: local list, direction column, remote list.
    auto* middle = new QHBoxLayout();
    middle->setContentsMargins(0, 0, 0, 0);
    middle->setSpacing(0);

    auto* localPane = new QVBoxLayout();
    localPane->setContentsMargins(12, 8, 12, 8);
    localPane->setSpacing(6);
    auto* localHead = new QHBoxLayout();
    auto* localTag = new QLabel(tr("THIS PC"), this);
    localTag->setObjectName(QStringLiteral("sectionLabel"));
    localHead->addWidget(localTag);
    m_LocalSummary = new QLabel(this);
    m_LocalSummary->setObjectName(QStringLiteral("dim"));
    localHead->addStretch(1);
    localHead->addWidget(m_LocalSummary);
    localPane->addLayout(localHead);
    m_LocalPath = new QLineEdit(this);
    localPane->addWidget(m_LocalPath);
    m_LocalList = new QListWidget(this);
    m_LocalList->setSelectionMode(QAbstractItemView::ExtendedSelection);
    localPane->addWidget(m_LocalList, 1);

    auto* localButtons = new QHBoxLayout();
    auto* upButton = new QPushButton(tr("Up"), this);
    localButtons->addWidget(upButton);
    localButtons->addStretch(1);
    localPane->addLayout(localButtons);

    auto* directionColumn = new QVBoxLayout();
    directionColumn->setContentsMargins(8, 10, 8, 10);
    directionColumn->setSpacing(8);
    auto* directionTag = new QLabel(tr("DIRECTION"), this);
    directionTag->setObjectName(QStringLiteral("sectionLabel"));
    directionTag->setAlignment(Qt::AlignCenter);
    directionColumn->addWidget(directionTag);
    m_SendButton = new QPushButton(QStringLiteral("↑\n") + tr("Send"), this);
    m_SendButton->setMinimumSize(84, 62);
    m_PullButton = new QPushButton(QStringLiteral("↓\n") + tr("Fetch"), this);
    m_PullButton->setMinimumSize(84, 62);
    m_PullButton->setObjectName(QStringLiteral("primary"));
    directionColumn->addWidget(m_SendButton);
    directionColumn->addWidget(m_PullButton);
    directionColumn->addStretch(1);

    auto* remotePane = new QVBoxLayout();
    remotePane->setContentsMargins(12, 8, 12, 8);
    remotePane->setSpacing(6);
    auto* remoteHead = new QHBoxLayout();
    auto* remoteTag = new QLabel(tr("HOST"), this);
    remoteTag->setObjectName(QStringLiteral("sectionLabel"));
    remoteHead->addWidget(remoteTag);
    m_RemoteSummary = new QLabel(this);
    m_RemoteSummary->setObjectName(QStringLiteral("dim"));
    remoteHead->addStretch(1);
    remoteHead->addWidget(m_RemoteSummary);
    remotePane->addLayout(remoteHead);
    auto* remotePathRow = new QHBoxLayout();
    m_RemoteStatus = new QLabel(tr("Desktop"), this);
    m_RemoteStatus->setObjectName(QStringLiteral("pathLabel"));
    remotePathRow->addWidget(m_RemoteStatus, 1);
    m_RefreshButton = new QPushButton(tr("Refresh"), this);
    remotePathRow->addWidget(m_RefreshButton);
    remotePane->addLayout(remotePathRow);
    m_RemoteList = new QListWidget(this);
    m_RemoteList->setSelectionMode(QAbstractItemView::ExtendedSelection);
    remotePane->addWidget(m_RemoteList, 1);

    middle->addLayout(localPane, 1);
    middle->addLayout(directionColumn, 0);
    middle->addLayout(remotePane, 1);
    root->addLayout(middle, 1);

    auto* queueDivider = new QFrame(this);
    queueDivider->setFrameShape(QFrame::HLine);
    queueDivider->setStyleSheet(QStringLiteral("color: #3C434E;"));
    root->addWidget(queueDivider);

    // Bottom queue.
    auto* queueHeader = new QHBoxLayout();
    queueHeader->setContentsMargins(14, 8, 14, 6);
    auto* queueTag = new QLabel(tr("QUEUE"), this);
    queueTag->setObjectName(QStringLiteral("sectionLabel"));
    queueHeader->addWidget(queueTag);
    m_QueueSummary = new QLabel(this);
    m_QueueSummary->setObjectName(QStringLiteral("dim"));
    queueHeader->addWidget(m_QueueSummary);
    queueHeader->addStretch(1);
    m_QueueTotals = new QLabel(this);
    m_QueueTotals->setObjectName(QStringLiteral("dim"));
    queueHeader->addWidget(m_QueueTotals);
    root->addLayout(queueHeader);

    m_QueueScroll = new QScrollArea(this);
    m_QueueScroll->setWidgetResizable(true);
    m_QueueScroll->setMinimumHeight(180);
    auto* queueHost = new QWidget(m_QueueScroll);
    m_QueueLayout = new QVBoxLayout(queueHost);
    m_QueueLayout->setContentsMargins(14, 0, 14, 8);
    m_QueueLayout->setSpacing(0);
    m_QueueLayout->addStretch(1);
    m_QueueScroll->setWidget(queueHost);
    root->addWidget(m_QueueScroll, 0);

    m_Status = new QLabel(this);
    m_Status->setObjectName(QStringLiteral("status"));
    m_Status->setContentsMargins(14, 0, 14, 8);
    root->addWidget(m_Status);

    connect(closeButton, &QPushButton::clicked, this, &QWidget::close);
    connect(m_RefreshButton, &QPushButton::clicked, this, &TransferWindow::refreshRemoteRequested);
    connect(upButton, &QPushButton::clicked, this, [this]() {
        QDir dir(m_LocalDirectory);
        if (dir.cdUp()) {
            setLocalDirectory(dir.absolutePath());
        }
    });
    connect(m_LocalPath, &QLineEdit::returnPressed, this,
            [this]() { setLocalDirectory(m_LocalPath->text()); });
    connect(m_LocalList, &QListWidget::itemSelectionChanged, this,
            [this]() { updateActionState(); });
    connect(m_RemoteList, &QListWidget::itemSelectionChanged, this,
            [this]() { updateActionState(); });
    connect(m_LocalList, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem* item) {
        const QString path = item->data(Qt::UserRole).toString();
        if (QFileInfo(path).isDir()) {
            setLocalDirectory(path);
        }
    });
    connect(m_SendButton, &QPushButton::clicked, this, [this]() {
        const QStringList paths = selectedLocalPaths();
        if (!paths.isEmpty()) {
            emit uploadRequested(paths);
        }
    });
    connect(m_PullButton, &QPushButton::clicked, this, [this]() {
        const QVector<RemoteEntry> entries = selectedRemoteEntries();
        if (!entries.isEmpty()) {
            emit downloadRequested(entries);
        }
    });
    connect(m_RateDown, &QPushButton::clicked, this, [this]() {
        m_RateLimit = qMax<qint64>(0, m_RateLimit - 5LL * 1024 * 1024 / 8);
        m_RateLabel->setText(m_RateLimit == 0 ? tr("Unlimited") : formatRate(m_RateLimit));
        emit rateLimitChanged(m_RateLimit);
    });
    connect(m_RateUp, &QPushButton::clicked, this, [this]() {
        m_RateLimit = qMin<qint64>(1LL << 30, m_RateLimit + 5LL * 1024 * 1024 / 8);
        m_RateLabel->setText(m_RateLimit == 0 ? tr("Unlimited") : formatRate(m_RateLimit));
        emit rateLimitChanged(m_RateLimit);
    });
    m_RateLabel->setText(tr("Unlimited"));
    updateActionState();
}
QString TransferWindow::formatBytes(qint64 bytes)
{
    if (bytes < 0) {
        return QStringLiteral("--");
    }
    static const char* units[] = { "B", "KB", "MB", "GB", "TB" };
    double value = static_cast<double>(bytes);
    int unit = 0;
    while (value >= 1024.0 && unit < 4) {
        value /= 1024.0;
        ++unit;
    }
    return (unit == 0 ? QString::number(static_cast<qint64>(value))
                      : QString::number(value, 'f', 1)) +
           QLatin1Char(' ') + QLatin1String(units[unit]);
}

QString TransferWindow::formatRate(double bytesPerSecond)
{
    if (bytesPerSecond <= 0.0) {
        return QStringLiteral("0 B/s");
    }
    return formatBytes(static_cast<qint64>(bytesPerSecond + 0.5)) + QStringLiteral("/s");
}

QString TransferWindow::formatRemaining(qint64 seconds)
{
    if (seconds < 0) {
        return QStringLiteral("--");
    }
    if (seconds < 60) {
        return QObject::tr("%1 s left").arg(seconds);
    }
    const qint64 minutes = seconds / 60;
    if (minutes < 60) {
        return QObject::tr("%1 min left").arg(minutes);
    }
    return QObject::tr("%1 h %2 min left").arg(minutes / 60).arg(minutes % 60);
}

void TransferWindow::setLocalDirectory(const QString& path)
{
    QDir dir(path);
    if (!dir.exists() && !path.isEmpty()) {
        showError(tr("That folder does not exist."));
        return;
    }
    m_LocalDirectory = dir.absolutePath();
    m_LocalPath->setText(m_LocalDirectory);
    refreshLocalList();
}

QString TransferWindow::localDirectory() const
{
    return m_LocalDirectory;
}

void TransferWindow::refreshLocalList()
{
    m_LocalList->clear();
    QDir dir(m_LocalDirectory);
    const QFileInfoList entries =
        dir.entryInfoList(QDir::Dirs | QDir::Files | QDir::NoDot, QDir::DirsFirst | QDir::Name);
    for (const QFileInfo& info : entries) {
        const QString label = info.isDir() ? info.fileName() + QLatin1Char('/') : info.fileName();
        auto* item = new QListWidgetItem(label, m_LocalList);
        item->setData(Qt::UserRole, info.absoluteFilePath());
        item->setData(Qt::UserRole + 1, info.size());
    }
    m_LocalSummary->setText(tr("%1 items").arg(entries.size()));
    updateActionState();
}

void TransferWindow::setRemoteEntries(const QVector<RemoteEntry>& entries, const QString& status)
{
    m_RemoteEntries = entries;
    m_RemoteList->clear();
    for (int i = 0; i < entries.size(); ++i) {
        auto* item = new QListWidgetItem(entries.at(i).name, m_RemoteList);
        // The index is the only thing stored: the vector itself is what the
        // transport reads, so a stale label can never be turned into a request.
        item->setData(Qt::UserRole, i);
    }
    m_RemoteSummary->setText(status.isEmpty() ? tr("%1 items").arg(entries.size()) : status);
    m_RemoteBusy = false;
    updateActionState();
}

void TransferWindow::setRemoteBusy(bool busy)
{
    m_RemoteBusy = busy;
    if (busy) {
        m_RemoteSummary->setText(tr("Reading host desktop..."));
    }
    updateActionState();
}

void TransferWindow::setQueue(TransferQueue* queue)
{
    if (m_Queue != nullptr) {
        disconnect(m_Queue, nullptr, this, nullptr);
    }
    m_Queue = queue;
    if (m_Queue != nullptr) {
        connect(m_Queue, &TransferQueue::changed, this, &TransferWindow::refreshQueue);
    }
    refreshQueue();
}

void TransferWindow::refreshQueue()
{
    if (m_Queue == nullptr) {
        m_QueueSummary->setText(QString());
        m_QueueTotals->setText(QString());
        return;
    }

    while (QLayoutItem* item = m_QueueLayout->takeAt(0)) {
        if (QWidget* widget = item->widget()) {
            widget->deleteLater();
        }
        delete item;
    }

    const QVector<TransferItem> items = m_Queue->items();
    for (const TransferItem& item : items) {
        auto* row = new QWidget(this);
        row->setFixedHeight(58);
        auto* rowLayout = new QHBoxLayout(row);
        rowLayout->setContentsMargins(0, 4, 0, 4);
        rowLayout->setSpacing(10);

        auto* glyph = new QLabel(directionGlyph(item.direction), row);
        glyph->setFixedWidth(18);
        glyph->setAlignment(Qt::AlignCenter);
        glyph->setStyleSheet(item.direction == TransferItem::Direction::Upload
                                 ? QStringLiteral("color: #C8FF4D; font-size: 15px;")
                                 : QStringLiteral("color: #39C5BB; font-size: 15px;"));
        rowLayout->addWidget(glyph);

        auto* info = new QWidget(row);
        info->setFixedWidth(240);
        auto* infoLayout = new QVBoxLayout(info);
        infoLayout->setContentsMargins(0, 0, 0, 0);
        infoLayout->setSpacing(2);
        auto* nameLabel = new QLabel(item.name, info);
        nameLabel->setStyleSheet(QStringLiteral("color: #EEF0EC; font-size: 11px;"));
        nameLabel->setToolTip(item.name);
        auto* detail = new QLabel(info);
        QStringList details;
        details << (item.total > 0
                        ? tr("%1 / %2").arg(formatBytes(item.done), formatBytes(item.total))
                        : formatBytes(item.done));
        details << stateText(item);
        if (item.state == TransferItem::State::Running) {
            const qint64 remain = m_Queue->remainingSeconds();
            if (remain >= 0) {
                details << formatRemaining(remain);
            }
        }
        detail->setText(details.join(QStringLiteral("  ·  ")));
        detail->setObjectName(QStringLiteral("dim"));
        infoLayout->addWidget(nameLabel);
        infoLayout->addWidget(detail);
        rowLayout->addWidget(info);

        auto* progress = new QProgressBar(row);
        progress->setRange(0, 1000);
        progress->setValue(static_cast<int>(item.fraction() * 1000));
        progress->setTextVisible(false);
        progress->setFixedHeight(5);
        if (item.state == TransferItem::State::Paused) {
            progress->setStyleSheet(
                QStringLiteral("QProgressBar { background: #2B3038; border: none; }"
                               "QProgressBar::chunk { background: #C8FF4D; }"));
        }
        rowLayout->addWidget(progress, 1);

        auto* percent = new QLabel(
            QStringLiteral("%1%").arg(static_cast<int>(item.fraction() * 100.0 + 0.5)), row);
        percent->setObjectName(QStringLiteral("dim"));
        percent->setFixedWidth(38);
        percent->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        rowLayout->addWidget(percent);

        auto* buttons = new QWidget(row);
        auto* buttonLayout = new QHBoxLayout(buttons);
        buttonLayout->setContentsMargins(0, 0, 0, 0);
        buttonLayout->setSpacing(6);
        if (item.active()) {
            auto* pause = new QPushButton(
                item.state == TransferItem::State::Paused ? tr("Resume") : tr("Pause"), buttons);
            const QString id = item.id;
            const bool nextPaused = item.state != TransferItem::State::Paused;
            connect(pause, &QPushButton::clicked, this,
                    [this, id, nextPaused]() { emit pauseRequested(id, nextPaused); });
            buttonLayout->addWidget(pause);
        }
        if (!item.finished()) {
            auto* cancel = new QPushButton(tr("Cancel"), buttons);
            const QString id = item.id;
            connect(cancel, &QPushButton::clicked, this,
                    [this, id]() { emit cancelRequested(id); });
            buttonLayout->addWidget(cancel);
        }
        if (item.state == TransferItem::State::Completed) {
            auto* open = new QPushButton(tr("Show"), buttons);
            open->setEnabled(false);
            buttonLayout->addWidget(open);
        }
        rowLayout->addWidget(buttons);

        m_QueueLayout->addWidget(row);
    }
    m_QueueLayout->addStretch(1);

    m_QueueSummary->setText(tr("%1 items · %2 running · %3 paused")
                                .arg(items.size())
                                .arg(m_Queue->activeCount() - m_Queue->pausedCount())
                                .arg(m_Queue->pausedCount()));
    m_QueueTotals->setText(
        tr("↓ %1   ↑ %2").arg(formatRate(m_Queue->bytesPerSecond())).arg(formatRate(0.0)));
}

QStringList TransferWindow::selectedLocalPaths() const
{
    QStringList paths;
    const QList<QListWidgetItem*> selected = m_LocalList->selectedItems();
    for (QListWidgetItem* item : selected) {
        paths << item->data(Qt::UserRole).toString();
    }
    return paths;
}

QVector<TransferWindow::RemoteEntry> TransferWindow::selectedRemoteEntries() const
{
    QVector<RemoteEntry> picked;
    const QList<QListWidgetItem*> selected = m_RemoteList->selectedItems();
    for (QListWidgetItem* item : selected) {
        const int index = item->data(Qt::UserRole).toInt();
        if (index >= 0 && index < m_RemoteEntries.size()) {
            const RemoteEntry& entry = m_RemoteEntries.at(index);
            if (!entry.directory) {
                picked.append(entry);
            }
        }
    }
    return picked;
}

void TransferWindow::updateActionState()
{
    const bool hasLocal = m_LocalList != nullptr && !m_LocalList->selectedItems().isEmpty();
    const bool hasRemote = m_RemoteList != nullptr && !m_RemoteList->selectedItems().isEmpty();
    if (m_SendButton != nullptr) {
        m_SendButton->setEnabled(hasLocal);
    }
    if (m_PullButton != nullptr) {
        m_PullButton->setEnabled(hasRemote && !m_RemoteBusy);
    }
    if (m_RefreshButton != nullptr) {
        m_RefreshButton->setEnabled(!m_RemoteBusy);
    }
}

void TransferWindow::setTransferPaused(const QString& id, bool paused)
{
    if (m_Queue == nullptr) {
        return;
    }
    m_Queue->setState(id, paused ? TransferItem::State::Paused : TransferItem::State::Running);
}

void TransferWindow::showError(const QString& message)
{
    if (m_Status != nullptr) {
        m_Status->setStyleSheet(QStringLiteral("color: #FF876F; font-size: 10px;"));
        m_Status->setText(message);
    }
}

void TransferWindow::showStatus(const QString& message)
{
    if (m_Status != nullptr) {
        m_Status->setStyleSheet(QStringLiteral("color: #AEB3AB; font-size: 10px;"));
        m_Status->setText(message);
    }
}

void TransferWindow::closeEvent(QCloseEvent* event)
{
    emit closeRequested();
    QWidget::closeEvent(event);
}

void TransferWindow::keyPressEvent(QKeyEvent* event)
{
    if (event->key() == Qt::Key_Escape) {
        close();
        return;
    }
    QWidget::keyPressEvent(event);
}
