#include "filetransfer.h"
#include <QDebug>

FileTransfer::FileTransfer(QTcpSocket* socket, QObject *parent)
    : QObject(parent)
    , m_socket(socket)
    , m_file(nullptr)
    , m_mode(None)
    , m_expectedBytes(0)
    , m_transferredBytes(0)
    , m_fileSize(0)
{
    connect(m_socket, &QTcpSocket::readyRead,     this, &FileTransfer::onReadyRead);
    connect(m_socket, &QTcpSocket::bytesWritten,  this, &FileTransfer::onBytesWritten);
}

FileTransfer::~FileTransfer()
{
    cancel();
}

bool FileTransfer::startUpload(const QString& filename, qint64 fileSize, qint64 resumeOffset)
{
    if (m_mode != None)
        return false;

    if (fileSize <= 0)
        return false;

    m_filename = filename;
    m_file     = new QFile(m_filename, this);

    QIODevice::OpenMode openMode = (resumeOffset > 0)
                                       ? QIODevice::ReadWrite
                                       : (QIODevice::WriteOnly | QIODevice::Truncate);

    if (!m_file->open(openMode)) {
        delete m_file;
        m_file = nullptr;
        return false;
    }

    if (resumeOffset > 0)
        m_file->seek(resumeOffset);

    m_mode             = Uploading;
    m_expectedBytes    = fileSize - resumeOffset;
    m_transferredBytes = 0;
    m_timer.start();

    qInfo() << "TCP Upload started:" << filename
            << "expect:" << m_expectedBytes << "resume offset:" << resumeOffset;
    return true;
}

bool FileTransfer::startDownload(const QString& filename, qint64 resumeOffset)
{
    if (m_mode != None)
        return false;

    m_filename = filename;
    m_file     = new QFile(m_filename, this);

    if (!m_file->exists() || !m_file->open(QIODevice::ReadOnly)) {
        delete m_file;
        m_file = nullptr;
        return false;
    }

    m_fileSize = m_file->size();

    if (resumeOffset >= m_fileSize) {
        delete m_file;
        m_file = nullptr;
        return false;
    }

    if (resumeOffset > 0)
        m_file->seek(resumeOffset);

    m_mode             = Downloading;
    m_transferredBytes = 0;
    m_expectedBytes    = m_fileSize - resumeOffset;
    m_timer.start();

    qInfo() << "TCP Download started:" << filename
            << "from offset" << resumeOffset << "size" << m_fileSize;

    sendNextChunk();
    return true;
}

bool FileTransfer::isActive() const
{
    return m_mode != None;
}

void FileTransfer::cancel()
{
    if (m_file) {
        m_file->close();
        delete m_file;
        m_file = nullptr;
    }
    m_mode             = None;
    m_transferredBytes = 0;
    m_expectedBytes    = 0;
    m_fileSize         = 0;
}

void FileTransfer::onReadyRead()
{
    if (m_mode != Uploading)
        return;
    processIncomingData();
}

void FileTransfer::processIncomingData()
{
    QByteArray data = m_socket->readAll();
    if (data.isEmpty())
        return;

    qint64 remaining = m_expectedBytes - m_transferredBytes;
    if (data.size() > remaining)
        data = data.left(static_cast<int>(remaining));

    qint64 written = m_file->write(data);
    if (written == -1) {
        qWarning() << "TCP Upload: file write error:" << m_file->errorString();
        emit transferFailed("Write error");
        cancel();
        return;
    }

    m_file->flush();
    m_transferredBytes += written;

    if (m_transferredBytes >= m_expectedBytes) {
        finishUpload();
    }
}

void FileTransfer::finishUpload()
{
    qint64  elapsed = m_timer.elapsed();
    QString br      = formatBitrate(m_transferredBytes, elapsed);

    qInfo() << "TCP Upload complete:" << m_filename
            << "bytes:" << m_transferredBytes
            << "time:" << elapsed << "ms"
            << "bitrate:" << br;

    emit transferCompleted(m_filename, m_transferredBytes, elapsed);

    QString response = QString("226 Upload complete. Bytes: %1. %2\r\n")
                           .arg(m_transferredBytes).arg(br);
    m_socket->write(response.toUtf8());
    m_socket->flush();

    cancel();
}

void FileTransfer::onBytesWritten(qint64)
{
    if (m_mode != Downloading)
        return;
    sendNextChunk();
}

void FileTransfer::sendNextChunk()
{
    if (m_mode != Downloading || !m_file)
        return;

    if (m_socket->bytesToWrite() > CHUNK_SIZE * 2)
        return;

    if (m_file->atEnd()) {
        qint64  elapsed = m_timer.elapsed();
        QString br      = formatBitrate(m_transferredBytes, elapsed);

        qInfo() << "TCP Download complete:" << m_filename
                << "bytes:" << m_transferredBytes
                << "time:" << elapsed << "ms"
                << "bitrate:" << br;

        m_socket->write(
            QString("\r\n226 Transfer complete. %1\r\n").arg(br).toUtf8());
        m_socket->flush();

        emit transferCompleted(m_filename, m_transferredBytes, elapsed);
        cancel();
        return;
    }

    QByteArray chunk = m_file->read(CHUNK_SIZE);
    if (chunk.isEmpty())
        return;

    m_socket->write(chunk);
    m_transferredBytes += chunk.size();
}

QString FileTransfer::formatBitrate(qint64 bytes, qint64 msecs)
{
    if (msecs == 0) return QStringLiteral("N/A");
    double bps = (bytes * 8.0) / (msecs / 1000.0);
    if (bps >= 1e9) return QString("%1 Gbps").arg(bps / 1e9, 0, 'f', 2);
    if (bps >= 1e6) return QString("%1 Mbps").arg(bps / 1e6, 0, 'f', 2);
    if (bps >= 1e3) return QString("%1 Kbps").arg(bps / 1e3, 0, 'f', 2);
    return QString("%1 bps").arg(bps, 0, 'f', 0);
}
