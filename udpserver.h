#ifndef UDPSERVER_H
#define UDPSERVER_H

#include <QObject>
#include <QUdpSocket>
#include <QTimer>
#include <QFile>
#include <QElapsedTimer>
#include <QHostAddress>
#include <QMap>
#include "udpprotocol.h"

struct PendingPacket {
    QByteArray data;
    qint64     sentAt      = 0;
    int        retries     = 0;
    qint64     payloadSize = 0;
};

struct UdpSession {
    QHostAddress addr;
    quint16      port      = 0;
    bool         connected = false;
    QElapsedTimer lastActivity;

    quint32  sendBase     = 0;
    quint32  nextSeq      = 0;
    quint16  remoteWnd    = UdpProto::SERVER_WINDOW;
    QMap<quint32, PendingPacket> sendWnd;
    QByteArray readAheadBuf;
    int        readAheadPos = 0;

    quint32    expectedSeq = 0;
    quint32    ackCounter  = 0;
    QMap<quint32, QByteArray> recvBuf;

    enum class Mode { None, Uploading, Downloading } mode = Mode::None;
    QString    filename;
    QFile*     file            = nullptr;
    qint64     fileSize        = 0;
    qint64     sessionBytes    = 0;
    qint64     ackedBytes      = 0;
    qint64     downloadStartOffset = 0;
    bool       eofFlagReceived = false;
    QElapsedTimer transferTimer;
    QByteArray writeBuf;

    ~UdpSession() {
        if (file) { file->close(); delete file; file = nullptr; }
    }

    QString key() const {
        return addr.toString() + QLatin1Char(':') + QString::number(port);
    }
};

class UdpServer : public QObject
{
    Q_OBJECT
public:
    explicit UdpServer(quint16 port, QObject* parent = nullptr);
    ~UdpServer();

    bool start();
    void stop();
    bool isRunning() const;

private slots:
    void onReadyRead();
    void onTimer();

private:
    void handlePacket(const QHostAddress& addr, quint16 port,
                      const UdpProto::Packet& pkt);
    void handleSyn(UdpSession* s, const UdpProto::Packet& pkt);
    void handleFin(UdpSession* s, const UdpProto::Packet& pkt);
    void handleAck(UdpSession* s, const UdpProto::Packet& pkt);
    void handleData(UdpSession* s, const UdpProto::Packet& pkt);
    void handleCmd(UdpSession* s, const UdpProto::Packet& pkt);
    void handleHeartbeat(UdpSession* s, const UdpProto::Packet& pkt);

    void sendRaw(const QHostAddress& addr, quint16 port, const QByteArray& data);
    void sendAck(UdpSession* s, quint32 ackNum);
    void sendCmdResp(UdpSession* s, const QString& resp);

    void startDownload(UdpSession* s, const QString& filename, qint64 offset);
    void startUpload(UdpSession* s, const QString& filename,
                     qint64 fileSize, qint64 offset);
    void refillReadAhead(UdpSession* s);
    QByteArray readNextChunk(UdpSession* s);
    void sendNextChunks(UdpSession* s);
    void flushWriteBuf(UdpSession* s);
    void finishUpload(UdpSession* s);
    void finishDownload(UdpSession* s);

    UdpSession* getOrCreate(const QHostAddress& addr, quint16 port);
    void        removeSession(const QString& key);
    QString     formatBitrate(qint64 bytes, qint64 ms) const;

    QUdpSocket*                m_socket;
    quint16                    m_port;
    QTimer*                    m_timer;
    QMap<QString, UdpSession*> m_sessions;
    QMap<QString, qint64>      m_partialUploads;
    QMap<QString, qint64>      m_partialDownloads;
};

#endif
