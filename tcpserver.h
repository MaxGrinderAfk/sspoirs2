#ifndef TCPSERVER_H
#define TCPSERVER_H

#include <QObject>
#include <QTimer>
#include <QFile>
#include <QElapsedTimer>
#include <QMap>
#include <QByteArray>
#include <QString>

#ifdef Q_OS_WIN
#  include <winsock2.h>
#  include <ws2tcpip.h>
typedef SOCKET socket_t;
static const socket_t INVALID_FD = INVALID_SOCKET;
#else
typedef int socket_t;
static const socket_t INVALID_FD = -1;
#endif

struct TcpClient {
    socket_t fd = INVALID_FD;
    QString  peerAddr;
    quint16  peerPort = 0;

    QByteArray inBuf;
    QByteArray outBuf;

    enum class Mode { None, Uploading, Downloading } mode = Mode::None;
    QFile*        file             = nullptr;
    qint64        expectedBytes    = 0;
    qint64        transferredBytes = 0;
    qint64        totalFileSize    = 0;
    QString       filename;
    QElapsedTimer transferTimer;
    QElapsedTimer lastActivity;

    ~TcpClient() {
        if (file) { file->close(); delete file; file = nullptr; }
    }
};

class TcpServer : public QObject
{
    Q_OBJECT
public:
    explicit TcpServer(quint16 port, QObject* parent = nullptr);
    ~TcpServer();

    bool start();
    void stop();
    bool isRunning() const;

private slots:
    void pollAndProcess();

private:
    void        acceptNew();
    void        readClient(TcpClient* c);
    void        writeClient(TcpClient* c);
    void        processLine(TcpClient* c, const QString& line);
    void        processUploadData(TcpClient* c);
    void        sendChunk(TcpClient* c);
    void        finishDownload(TcpClient* c);
    void        finishUpload(TcpClient* c);
    void        removeClient(socket_t fd);
    void        queueResponse(TcpClient* c, const QString& msg);
    QString     partialKey(TcpClient* c) const;
    QString     formatBitrate(qint64 bytes, qint64 ms);

    socket_t                    m_serverFd;
    quint16                     m_port;
    bool                        m_running;
    QTimer*                     m_timer;
    QMap<socket_t, TcpClient*>  m_clients;
    QMap<QString, qint64>       m_partialUploads;
    QMap<QString, qint64>       m_partialDownloads;

    static const qint64 CHUNK_SIZE      = 65536;
    static const int    KEEPALIVE_MS    = 60000;
    static const int    POLL_INTERVAL   = 1;
};

#endif
