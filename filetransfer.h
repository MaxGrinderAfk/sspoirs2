#ifndef FILETRANSFER_H
#define FILETRANSFER_H

#include <QObject>
#include <QTcpSocket>
#include <QFile>
#include <QElapsedTimer>

class FileTransfer : public QObject
{
    Q_OBJECT

public:
    explicit FileTransfer(QTcpSocket* socket, QObject *parent = nullptr);
    ~FileTransfer();

    bool startUpload(const QString& filename, qint64 fileSize, qint64 resumeOffset = 0);
    bool startDownload(const QString& filename, qint64 resumeOffset = 0);
    bool isActive() const;
    void cancel();

signals:
    void transferCompleted(const QString& filename, qint64 bytes, qint64 msecs);
    void transferFailed(const QString& error);

private slots:
    void onReadyRead();
    void onBytesWritten(qint64 bytes);

private:
    void sendNextChunk();
    void processIncomingData();
    void finishUpload();
    QString formatBitrate(qint64 bytes, qint64 msecs);

    enum TransferMode { None, Uploading, Downloading };

    QTcpSocket*   m_socket;
    QFile*        m_file;
    TransferMode  m_mode;
    QString       m_filename;
    qint64        m_expectedBytes;
    qint64        m_transferredBytes;
    qint64        m_fileSize;
    QElapsedTimer m_timer;

    static const qint64 CHUNK_SIZE = 65536;
};

#endif
