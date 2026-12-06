#include "fileoffersender.h"

#include "clipboardlogging.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRandomGenerator>

namespace {

// Windows device names the host refuses whatever the extension.
bool isReservedDeviceName(const QString& stem)
{
    static const QStringList kReserved = {
        QStringLiteral("con"),  QStringLiteral("prn"),  QStringLiteral("aux"),
        QStringLiteral("nul"),  QStringLiteral("com1"), QStringLiteral("com2"),
        QStringLiteral("com3"), QStringLiteral("com4"), QStringLiteral("com5"),
        QStringLiteral("com6"), QStringLiteral("com7"), QStringLiteral("com8"),
        QStringLiteral("com9"), QStringLiteral("lpt1"), QStringLiteral("lpt2"),
        QStringLiteral("lpt3"), QStringLiteral("lpt4"), QStringLiteral("lpt5"),
        QStringLiteral("lpt6"), QStringLiteral("lpt7"), QStringLiteral("lpt8"),
        QStringLiteral("lpt9"),
    };
    return kReserved.contains(stem.trimmed().toLower());
}

}  // namespace

FileOfferSender::FileOfferSender(QObject* parent) : QObject(parent) {}

QString FileOfferSender::makeOfferId()
{
    QByteArray random(32, Qt::Uninitialized);
    for (int i = 0; i < random.size(); i += 4) {
        const quint32 value = QRandomGenerator::system()->generate();
        for (int b = 0; b < 4 && i + b < random.size(); ++b) {
            random[i + b] = char((value >> (8 * b)) & 0xFF);
        }
    }
    return QString::fromLatin1(random.toHex());
}

bool FileOfferSender::isSafeComponent(const QString& name)
{
    if (name.isEmpty() || name == QStringLiteral(".") || name == QStringLiteral("..")) {
        return false;
    }
    for (const QChar c : name) {
        const char16_t u = c.unicode();
        if (u < 0x20) {
            return false;
        }
        if (QStringLiteral("<>:\"/\\|?*").contains(c)) {
            return false;
        }
    }
    if (name.endsWith(QLatin1Char('.')) || name.endsWith(QLatin1Char(' '))) {
        return false;
    }
    const int dot = name.indexOf(QLatin1Char('.'));
    const QString stem = (dot < 0 ? name : name.left(dot)).trimmed();
    return !isReservedDeviceName(stem);
}

bool FileOfferSender::appendPath(const QString& absolute, const QString& relative, int depth,
                                 QJsonArray& outEntries, QStringList& outRelativePaths,
                                 QStringList& outLocalPaths, qint64& outTotal, QString& outError)
{
    if (depth > MAX_DEPTH) {
        outError = QStringLiteral("folders are nested too deeply");
        return false;
    }
    if (outEntries.size() >= MAX_ENTRIES) {
        outError = QStringLiteral("too many files");
        return false;
    }

    const QFileInfo info(absolute);
    // Links and junctions are skipped, never followed: the host would read a
    // different tree than the one the user sees.
    if (info.isSymLink() || info.isJunction()) {
        return true;
    }

    for (const QString& component : relative.split(QLatin1Char('/'))) {
        if (!isSafeComponent(component)) {
            outError = QStringLiteral("name the host cannot accept: %1").arg(component);
            return false;
        }
    }
    if (relative.toUtf8().isEmpty()) {
        outError = QStringLiteral("empty path");
        return false;
    }

    const auto push = [&](bool dir, qint64 size) {
        QJsonObject entry{ { QStringLiteral("path"), relative },
                           { QStringLiteral("size"), double(dir ? 0 : size) },
                           { QStringLiteral("dir"), dir },
                           { QStringLiteral("mtime"), double(info.lastModified().toSecsSinceEpoch()) } };
        outEntries.append(entry);
        outRelativePaths.append(relative);
        outLocalPaths.append(dir ? QString() : absolute);
        if (!dir) {
            outTotal += size;
        }
    };

    if (info.isDir()) {
        push(true, 0);
        // Parents first: list this folder, then walk into it depth first, which
        // is the order the host requires for every parent to precede its children.
        QDir dir(absolute);
        const QFileInfoList children =
            dir.entryInfoList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden |
                                  QDir::System,
                              QDir::Name | QDir::DirsFirst);
        for (const QFileInfo& child : children) {
            const QString childRelative = relative + QLatin1Char('/') + child.fileName();
            if (!appendPath(child.absoluteFilePath(), childRelative, depth + 1, outEntries,
                            outRelativePaths, outLocalPaths, outTotal, outError)) {
                return false;
            }
        }
        return true;
    }

    if (!info.isFile()) {
        return true;
    }
    const qint64 size = info.size();
    if (size < 0 || size > MAX_FILE_BYTES) {
        outError = QStringLiteral("%1 is too large").arg(info.fileName());
        return false;
    }
    push(false, size);
    return true;
}

bool FileOfferSender::buildEntries(const QStringList& paths, QJsonArray& outEntries,
                                   QStringList& outRelativePaths, QStringList& outLocalPaths,
                                   qint64& outTotal, QString& outError)
{
    for (const QString& path : paths) {
        const QFileInfo info(path);
        if (!info.exists()) {
            outError = QStringLiteral("%1 no longer exists").arg(info.fileName());
            return false;
        }
        if (!appendPath(info.absoluteFilePath(), info.fileName(), 0, outEntries, outRelativePaths,
                        outLocalPaths, outTotal, outError)) {
            return false;
        }
    }
    if (outEntries.isEmpty()) {
        outError = QStringLiteral("nothing to offer");
        return false;
    }
    return true;
}

void FileOfferSender::offer(const QStringList& paths)
{
    QString offerId, error;
    QStringList localPaths;
    const QByteArray payload = buildOffer(paths, offerId, localPaths, error);
    if (payload.isEmpty()) {
        ClipboardLog::warn("FileOfferSender: %s", error.toUtf8().constData());
        emit failed(error);
        return;
    }
    ClipboardLog::info("FileOfferSender: offered %d entries as %s",
                       static_cast<int>(localPaths.size()), offerId.toUtf8().constData());
    emit offerReady(payload, offerId, localPaths);
}

QByteArray FileOfferSender::buildOffer(const QStringList& paths, QString& outOfferId,
                                       QStringList& outLocalPaths, QString& outError) const
{
    QJsonArray entries;
    QStringList relativePaths;
    qint64 total = 0;
    if (!buildEntries(paths, entries, relativePaths, outLocalPaths, total, outError)) {
        return QByteArray();
    }

    outOfferId = makeOfferId();
    QJsonObject offer{ { QStringLiteral("id"), outOfferId },
                       { QStringLiteral("files"), entries },
                       { QStringLiteral("total_size"), double(total) } };
    return QJsonDocument(offer).toJson(QJsonDocument::Compact);
}
