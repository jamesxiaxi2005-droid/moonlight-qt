#include "streaming/clipboardsync.h"
#include "streaming/fileoffersender.h"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QTextStream>

namespace {

bool check(bool value, const char* name, QTextStream& err)
{
    if (!value) {
        err << "FAIL: " << name << '\n';
        err.flush();
    }
    return value;
}

QStringList pathsOf(const QJsonArray& entries)
{
    QStringList out;
    for (const QJsonValue& value : entries) {
        out.append(value.toObject().value(QStringLiteral("path")).toString());
    }
    return out;
}

}  // namespace

bool runFileOfferSenderTests(QTextStream& err)
{
    bool ok = true;

    {
        const QString id = FileOfferSender::makeOfferId();
        ok &= check(id.size() == 64 && id == id.toLower() &&
                        id.count(QRegularExpression(QStringLiteral("[0-9a-f]"))) == 64,
                    "offer id is 64 lower-case hex", err);
        ok &= check(FileOfferSender::makeOfferId() != id, "offer ids differ", err);
    }

    {
        ok &= check(FileOfferSender::isSafeComponent("notes.txt") &&
                        FileOfferSender::isSafeComponent(QString::fromUtf8("存档.sav")),
                    "plain names are safe", err);
        ok &= check(!FileOfferSender::isSafeComponent("a/b") &&
                        !FileOfferSender::isSafeComponent("a:b") &&
                        !FileOfferSender::isSafeComponent("..") &&
                        !FileOfferSender::isSafeComponent(""),
                    "separators and traversal rejected", err);
        ok &= check(!FileOfferSender::isSafeComponent("trail.") &&
                        !FileOfferSender::isSafeComponent("trail "),
                    "trailing dot or space rejected", err);
        ok &= check(!FileOfferSender::isSafeComponent("CON") &&
                        !FileOfferSender::isSafeComponent("con.txt") &&
                        !FileOfferSender::isSafeComponent("LPT1.log"),
                    "reserved device names rejected", err);
        ok &= check(FileOfferSender::isSafeComponent("COM0") &&
                        FileOfferSender::isSafeComponent("LPT10"),
                    "names outside the reserved set pass", err);
    }

    {
        // A folder must be listed before everything inside it.
        QTemporaryDir dir;
        QDir(dir.path()).mkpath("tree/sub");
        QFile(dir.filePath("tree/top.txt")).open(QIODevice::WriteOnly);
        QFile(dir.filePath("tree/sub/inner.txt")).open(QIODevice::WriteOnly);

        QJsonArray entries;
        QStringList relative, local;
        qint64 total = 0;
        QString error;
        ok &= check(FileOfferSender::buildEntries({ dir.filePath("tree") }, entries, relative, local,
                                                  total, error),
                    "folder expands", err);
        const QStringList order = pathsOf(entries);
        ok &= check(order.indexOf("tree") == 0 && order.indexOf("tree/sub") == 1 &&
                        order.indexOf("tree/sub/inner.txt") == 2,
                    "parents precede their children", err);
        ok &= check(entries.first().toObject().value(QStringLiteral("dir")).toBool(),
                    "folder entry marked as dir", err);
        ok &= check(relative == order, "relative paths line up with the entries", err);
        ok &= check(local.size() == order.size() && local.value(0).isEmpty(),
                    "folder entries carry no local file", err);
    }

    {
        QTemporaryDir dir;
        QFile flat(dir.filePath("one.bin"));
        flat.open(QIODevice::WriteOnly);
        flat.write("abc");
        flat.close();

        FileOfferSender sender;
        QString offerId, error;
        QStringList localPaths;
        const QByteArray payload = sender.buildOffer({ dir.filePath("one.bin") }, offerId,
                                                     localPaths, error);
        const QJsonObject offer = QJsonDocument::fromJson(payload).object();
        ok &= check(!payload.isEmpty() && offer.value(QStringLiteral("id")).toString() == offerId &&
                        offerId.size() == 64,
                    "offer carries its id", err);
        ok &= check(offer.value(QStringLiteral("total_size")).toDouble() == 3,
                    "offer total matches the entries", err);
        ok &= check(localPaths == QStringList{ dir.filePath("one.bin") },
                    "local path recorded for chunk answers", err);
    }

    {
        FileOfferSender sender;
        QString offerId, error;
        QStringList localPaths;
        ok &= check(sender.buildOffer({}, offerId, localPaths, error).isEmpty() && !error.isEmpty(),
                    "empty offer rejected", err);
        ok &= check(sender.buildOffer({ "C:/definitely/not/here" }, offerId, localPaths, error)
                            .isEmpty() &&
                        !error.isEmpty(),
                    "missing path rejected", err);
    }

    return ok;
}
