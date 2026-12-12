#pragma once

#include <QObject>
#include <QString>
#include <QVector>

// One row of the transfer window's queue.
struct TransferItem
{
    enum class Direction
    {
        Upload,
        Download
    };
    enum class State
    {
        Queued,
        Running,
        Paused,
        Completed,
        Failed,
        Cancelled
    };

    QString id;
    QString name;
    Direction direction = Direction::Download;
    State state = State::Queued;
    qint64 total = -1; // -1 when the size is not known yet
    qint64 done = 0;
    QString error;

    double fraction() const
    {
        if (total <= 0) {
            return 0.0;
        }
        const double f = static_cast<double>(done) / static_cast<double>(total);
        return f < 0.0 ? 0.0 : (f > 1.0 ? 1.0 : f);
    }

    bool active() const { return state == State::Running || state == State::Paused; }
    bool finished() const
    {
        return state == State::Completed || state == State::Failed || state == State::Cancelled;
    }
};

// The queue behind the transfer window. Holds no sockets and touches no files,
// so the state machine can be exercised without a host, a UI or a network.
class TransferQueue : public QObject
{
    Q_OBJECT

public:
    explicit TransferQueue(QObject* parent = nullptr);

    QString add(const QString& name, TransferItem::Direction direction, qint64 total = -1);
    bool contains(const QString& id) const;
    const TransferItem* find(const QString& id) const;

    void setState(const QString& id, TransferItem::State state);
    void setProgress(const QString& id, qint64 done, qint64 total = -1);
    void fail(const QString& id, const QString& error);

    void clearFinished();

    QVector<TransferItem> items() const { return m_Items; }
    int activeCount() const;
    int pausedCount() const;

    // Bytes per second across the running transfers, from the last two
    // samples. Returns 0 until two samples exist.
    double bytesPerSecond() const { return m_BytesPerSecond; }
    // Seconds left for everything still running, or -1 when it cannot be told.
    qint64 remainingSeconds() const;

signals:
    void changed();

private:
    TransferItem* mutableFind(const QString& id);
    int indexOf(const QString& id) const;
    void sampleRate();

    QVector<TransferItem> m_Items;
    qint64 m_LastSampleMs = -1;
    qint64 m_LastSampleDone = 0;
    double m_BytesPerSecond = 0.0;
    int m_NextId = 1;
};
