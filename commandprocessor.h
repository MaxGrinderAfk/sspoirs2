#ifndef COMMANDPROCESSOR_H
#define COMMANDPROCESSOR_H

#include <QObject>
#include <QString>
#include <QStringList>

class FileTransfer;

class CommandProcessor : public QObject
{
    Q_OBJECT

public:
    explicit CommandProcessor(QObject *parent = nullptr);
    
    QString processCommand(const QString& command, FileTransfer* fileTransfer);

private:
    QString handleEcho(const QStringList& args);
    QString handleTime();
    QString handleClose();
    QString handleUpload(const QStringList& args, FileTransfer* fileTransfer);
    QString handleDownload(const QStringList& args, FileTransfer* fileTransfer);
    QString handleUnknown(const QString& command);
};

#endif
