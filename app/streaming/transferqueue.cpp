#include "transferqueue.h"

#include <QDateTime>

TransferQueue::TransferQueue(QObject* parent) : QObject(parent) {}

int TransferQueue::indexOf(const QString& id) const
{
    for (int i = 0; i < m_Items.size(); ++i) {
        if (m_Items.at(i).id == id) {
            return i;
        }
    }
    return -1;
}

TransferItem* TransferQueue::mutableFind(const QString& id)
{
    const int index = indexOf(id);
    return index < 0 ? nullptr : &m_Items[index];
}

bool TransferQueue::contains(const QString& id) const
{
    return indexOf(id) >= 0;
}

const TransferItem* TransferQueue::find(const QString& id) const
{
    const int index = indexOf(id);
    return index < 0 ? nullptr : &m_Items.at(index);
}

QString TransferQueue::add(const QString& name, TransferItem::Direction direction, qint64 total)
{
    TransferItem item;
    item.id = QString::number(m_NextId++);
    item.name = name;
    item.direction = direction;
    item.total = total;
    m_Items.append(item);
    sampleRate();
    emit changed();
    return item.id;
}

void TransferQueue::setState(const QString& id, TransferItem::State state)
{
    TransferItem* item = mutableFind(id);
    if (item == nullptr || item->state == state) {
        return;
    }
    item->state = state;
    if (state == TransferItem::State::Completed && item->total > 0) {
        item->done = item->total;
    }
    sampleRate();
    emit changed();
}

void TransferQueue::setProgress(const QString& id, qint64 done, qint64 total)
{
    TransferItem* item = mutableFind(id);
    if (item == nullptr) {
        return;
    }
    item->done = done;
    if (total >= 0) {
        item->total = total;
    }
    sampleRate();
    emit changed();
}

void TransferQueue::fail(const QString& id, const QString& error)
{
    TransferItem* item = mutableFind(id);
    if (item == nullptr) {
        return;
    }
    item->state = TransferItem::State::Failed;
    item->error = error;
    sampleRate();
    emit changed();
}

void TransferQueue::clearFinished()
{
    const int before = m_Items.size();
    for (int i = m_Items.size() - 1; i >= 0; --i) {
        if (m_Items.at(i).finished()) {
            m_Items.removeAt(i);
        }
    }
    if (m_Items.size() != before) {
        sampleRate();
        emit changed();
    }
}

int TransferQueue::activeCount() const
{
    int count = 0;
    for (const TransferItem& item : m_Items) {
        if (item.active()) {
            ++count;
        }
    }
    return count;
}

int TransferQueue::pausedCount() const
{
    int count = 0;
    for (const TransferItem& item : m_Items) {
        if (item.state == TransferItem::State::Paused) {
            ++count;
        }
    }
    return count;
}

void TransferQueue::sampleRate()
{
    qint64 totalDone = 0;
    for (const TransferItem& item : m_Items) {
        if (item.state == TransferItem::State::Running) {
            totalDone += item.done;
        }
    }
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (m_LastSampleMs >= 0 && now > m_LastSampleMs) {
        const qint64 delta = totalDone - m_LastSampleDone;
        const qint64 elapsed = now - m_LastSampleMs;
        // Only trust a sample after a meaningful slice of time; the queue is
        // poked on every chunk and per-chunk deltas are pure noise.
        if (elapsed >= 200) {
            m_BytesPerSecond = delta > 0 ? static_cast<double>(delta) * 1000.0 / elapsed : 0.0;
            m_LastSampleMs = now;
            m_LastSampleDone = totalDone;
        }
    } else if (m_LastSampleMs < 0) {
        m_LastSampleMs = now;
        m_LastSampleDone = totalDone;
    }
}

qint64 TransferQueue::remainingSeconds() const
{
    if (m_BytesPerSecond <= 0.0) {
        return -1;
    }
    qint64 remaining = 0;
    for (const TransferItem& item : m_Items) {
        if (item.state == TransferItem::State::Running && item.total > 0) {
            remaining += item.total - item.done;
        }
    }
    if (remaining <= 0) {
        return -1;
    }
    return static_cast<qint64>(remaining / m_BytesPerSecond + 0.5);
}
