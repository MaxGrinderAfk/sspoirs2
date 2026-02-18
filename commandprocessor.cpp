#include "commandprocessor.h"
#include "filetransfer.h"
#include <QDateTime>

CommandProcessor::CommandProcessor(QObject *parent)
    : QObject(parent)
{
}

QString CommandProcessor::processCommand(const QString& command, FileTransfer* fileTransfer)
{
    QStringList parts = command.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (parts.isEmpty())
        return "500 Empty command\r\n";

    QString     cmd  = parts[0].toUpper();
    QStringList args = parts.mid(1);

    if (cmd == QLatin1String("ECHO"))     return handleEcho(args);
    if (cmd == QLatin1String("TIME"))     return handleTime();
    if (cmd == QLatin1String("CLOSE") ||
        cmd == QLatin1String("EXIT")  ||
        cmd == QLatin1String("QUIT"))     return handleClose();
    if (cmd == QLatin1String("UPLOAD"))   return handleUpload(args, fileTransfer);
    if (cmd == QLatin1String("DOWNLOAD")) return handleDownload(args, fileTransfer);

    return QString("500 Unknown command: %1\r\n").arg(cmd);
}

QString CommandProcessor::handleEcho(const QStringList& args)
{
    return QString("200 %1\r\n").arg(args.join(QLatin1Char(' ')));
}

QString CommandProcessor::handleTime()
{
    return QString("200 %1\r\n")
    .arg(QDateTime::currentDateTime().toString("yyyy-MM-dd HH:mm:ss"));
}

QString CommandProcessor::handleClose()
{
    return QStringLiteral("CLOSE");
}

QString CommandProcessor::handleUpload(const QStringList& args, FileTransfer* fileTransfer)
{
    if (args.size() < 2)
        return "500 Usage: UPLOAD filename filesize [offset]\r\n";

    QString filename = args[0];
    bool    ok       = false;
    qint64  fileSize = args[1].toLongLong(&ok);
    if (!ok || fileSize <= 0)
        return "500 Invalid filesize\r\n";

    qint64 offset = 0;
    if (args.size() > 2) {
        offset = args[2].toLongLong(&ok);
        if (!ok || offset < 0)
            return "500 Invalid offset\r\n";
    }

    if (!fileTransfer->startUpload(filename, fileSize, offset))
        return "500 Failed to start upload\r\n";

    return QString("200 Ready to receive %1 (%2 bytes) from offset %3\r\n")
        .arg(filename).arg(fileSize).arg(offset);
}

QString CommandProcessor::handleDownload(const QStringList& args, FileTransfer* fileTransfer)
{
    if (args.isEmpty())
        return "500 Usage: DOWNLOAD filename [offset]\r\n";

    QString filename = args[0];
    qint64  offset   = 0;

    if (args.size() > 1) {
        bool ok;
        offset = args[1].toLongLong(&ok);
        if (!ok || offset < 0)
            return "500 Invalid offset\r\n";
    }

    if (!fileTransfer->startDownload(filename, offset))
        return "404 File not found or cannot be opened\r\n";

    return QString("200 Sending file %1 from offset %2 size %3\r\n")
        .arg(filename).arg(offset).arg(QFile(filename).size());
}
