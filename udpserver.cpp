#include "udpserver.h"
#include <QDebug>
#include <QDateTime>

#ifdef Q_OS_WIN
#include <winsock2.h>
#else
#include <sys/socket.h>
#endif

using namespace UdpProto;

static void enlargeSocketBuffers(QUdpSocket* sock)
{
    int fd   = static_cast<int>(sock->socketDescriptor());
    int size = 32 * 1024 * 1024;
#ifdef Q_OS_WIN
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF,
               reinterpret_cast<const char*>(&size), sizeof(size));
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF,
               reinterpret_cast<const char*>(&size), sizeof(size));
#else
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
#endif
}

UdpServer::UdpServer(quint16 port, QObject* parent)
    : QObject(parent)
    , m_socket(new QUdpSocket(this))
    , m_port(port)
    , m_timer(new QTimer(this))
{
    connect(m_socket, &QUdpSocket::readyRead, this, &UdpServer::onReadyRead);
    connect(m_timer,  &QTimer::timeout,        this, &UdpServer::onTimer);
}

UdpServer::~UdpServer()
{
    stop();
}

bool UdpServer::start()
{
    if (!m_socket->bind(QHostAddress::Any, m_port)) {
        qCritical() << "UDP: bind failed:" << m_socket->errorString();
        return false;
    }
    enlargeSocketBuffers(m_socket);
    m_timer->start(TIMER_INTERVAL);
    qInfo() << "UDP Server started on port" << m_port;
    return true;
}

void UdpServer::stop()
{
    m_timer->stop();
    qDeleteAll(m_sessions);
    m_sessions.clear();
    if (m_socket->state() != QAbstractSocket::UnconnectedState)
        m_socket->close();
}

bool UdpServer::isRunning() const
{
    return m_socket->state() == QAbstractSocket::BoundState;
}

void UdpServer::onReadyRead()
{
    while (m_socket->hasPendingDatagrams()) {
        QByteArray buf(static_cast<int>(m_socket->pendingDatagramSize()), 0);
        QHostAddress addr;
        quint16 port = 0;
        m_socket->readDatagram(buf.data(), buf.size(), &addr, &port);
        Packet pkt;
        if (Packet::parse(buf, pkt))
            handlePacket(addr, port, pkt);
    }
}

UdpSession* UdpServer::getOrCreate(const QHostAddress& addr, quint16 port)
{
    QString k = addr.toString() + QLatin1Char(':') + QString::number(port);
    if (!m_sessions.contains(k)) {
        auto* s = new UdpSession;
        s->addr = addr;
        s->port = port;
        s->lastActivity.start();
        m_sessions[k] = s;
    }
    return m_sessions[k];
}

void UdpServer::removeSession(const QString& key)
{
    if (m_sessions.contains(key))
        delete m_sessions.take(key);
}

void UdpServer::handlePacket(const QHostAddress& addr, quint16 port, const Packet& pkt)
{
    UdpSession* s = getOrCreate(addr, port);
    s->lastActivity.restart();

    switch (pkt.type) {
    case Type::SYN:  handleSyn(s, pkt);       break;
    case Type::FIN:  handleFin(s, pkt);       break;
    case Type::ACK:  handleAck(s, pkt);       break;
    case Type::DATA: handleData(s, pkt);      break;
    case Type::CMD:  handleCmd(s, pkt);       break;
    case Type::HB:   handleHeartbeat(s, pkt); break;
    default: break;
    }
}

void UdpServer::handleSyn(UdpSession* s, const Packet& pkt)
{
    s->connected    = true;
    s->sendBase     = 0;
    s->nextSeq      = 0;
    s->expectedSeq  = 0;
    s->ackCounter   = 0;
    s->readAheadPos = 0;
    s->remoteWnd    = pkt.window > 0 ? pkt.window : SERVER_WINDOW;
    s->sendWnd.clear();
    s->recvBuf.clear();
    s->writeBuf.clear();
    s->readAheadBuf.clear();

    if (s->mode != UdpSession::Mode::None) {
        if (s->file) { s->file->close(); delete s->file; s->file = nullptr; }
        s->mode = UdpSession::Mode::None;
    }

    qInfo() << "UDP: SYN from" << s->key() << "window" << s->remoteWnd;

    Packet resp;
    resp.type    = Type::SYN_ACK;
    resp.seq     = 0;
    resp.ack     = pkt.seq + 1;
    resp.window  = SERVER_WINDOW;
    resp.payload = QByteArray("220 Welcome to UDP Server\r\n");
    sendRaw(s->addr, s->port, resp.serialize());
}

void UdpServer::handleFin(UdpSession* s, const Packet& pkt)
{
    Packet resp;
    resp.type = Type::FIN_ACK;
    resp.ack  = pkt.seq + 1;
    sendRaw(s->addr, s->port, resp.serialize());
    qInfo() << "UDP: FIN from" << s->key();
    removeSession(s->key());
}

void UdpServer::handleAck(UdpSession* s, const Packet& pkt)
{
    if (s->mode != UdpSession::Mode::Downloading)
        return;

    s->remoteWnd = pkt.window > 0 ? pkt.window : SERVER_WINDOW;
    quint32 ackNum = pkt.ack;

    auto it = s->sendWnd.begin();
    while (it != s->sendWnd.end() && it.key() < ackNum) {
        s->ackedBytes += it.value().payloadSize;
        it = s->sendWnd.erase(it);
    }
    s->sendBase = ackNum;

    QString dlKey = s->addr.toString() + QLatin1Char(':') + s->filename;
    m_partialDownloads[dlKey] = s->downloadStartOffset + s->ackedBytes;

    bool fileExhausted = s->file
                         && s->file->atEnd()
                         && (s->readAheadPos >= s->readAheadBuf.size());

    if (s->sendWnd.isEmpty() && fileExhausted) {
        finishDownload(s);
        return;
    }

    sendNextChunks(s);
}

void UdpServer::handleData(UdpSession* s, const Packet& pkt)
{
    if (s->mode != UdpSession::Mode::Uploading)
        return;

    quint32 seq   = pkt.seq;
    bool    isEof = (pkt.flags & FLAG_EOF) != 0;

    if (seq == s->expectedSeq) {
        s->writeBuf.append(pkt.payload);
        s->sessionBytes += pkt.payload.size();
        s->expectedSeq++;
        s->ackCounter++;

        while (s->recvBuf.contains(s->expectedSeq)) {
            QByteArray d = s->recvBuf.take(s->expectedSeq);
            s->writeBuf.append(d);
            s->sessionBytes += d.size();
            s->expectedSeq++;
            s->ackCounter++;
        }

        bool hasGap = !s->recvBuf.isEmpty();
        if (isEof || hasGap || s->ackCounter >= static_cast<quint32>(ACK_BATCH)) {
            sendAck(s, s->expectedSeq);
            s->ackCounter = 0;
        }

        if (s->writeBuf.size() >= WRITE_BUF_SIZE)
            flushWriteBuf(s);

    } else if (seq > s->expectedSeq) {
        if (!s->recvBuf.contains(seq))
            s->recvBuf[seq] = pkt.payload;
        sendAck(s, s->expectedSeq);
        s->ackCounter = 0;
    } else {
        sendAck(s, s->expectedSeq);
    }

    if (isEof && !s->eofFlagReceived) {
        s->eofFlagReceived = true;
        sendAck(s, s->expectedSeq);
        finishUpload(s);
    }
}

void UdpServer::handleCmd(UdpSession* s, const Packet& pkt)
{
    if (!s->connected) {
        sendCmdResp(s, "530 Not connected\r\n");
        return;
    }

    QString     command = QString::fromUtf8(pkt.payload).trimmed();
    QStringList parts   = command.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (parts.isEmpty()) {
        sendCmdResp(s, "500 Empty command\r\n");
        return;
    }

    qInfo() << "UDP CMD from" << s->key() << ":" << command;
    QString cmd = parts[0].toUpper();

    if (cmd == QLatin1String("ECHO")) {
        sendCmdResp(s, QString("200 %1\r\n")
                        .arg(parts.size() > 1 ? parts.mid(1).join(QLatin1Char(' ')) : QString()));
    } else if (cmd == QLatin1String("TIME")) {
        sendCmdResp(s, QString("200 %1\r\n")
                        .arg(QDateTime::currentDateTime().toString("yyyy-MM-dd HH:mm:ss")));
    } else if (cmd == QLatin1String("CLOSE") || cmd == QLatin1String("QUIT") ||
               cmd == QLatin1String("EXIT")) {
        sendCmdResp(s, "221 Goodbye\r\n");
    } else if (cmd == QLatin1String("DOWNLOAD")) {
        if (parts.size() < 2) {
            sendCmdResp(s, "500 Usage: DOWNLOAD filename [offset]\r\n");
            return;
        }
        qint64 offset = parts.size() > 2 ? parts[2].toLongLong() : 0;
        if (offset == 0) {
            QString dlKey = s->addr.toString() + QLatin1Char(':') + parts[1];
            if (m_partialDownloads.contains(dlKey)) {
                offset = m_partialDownloads[dlKey];
                qInfo() << "UDP: auto-resuming download of" << parts[1]
                        << "from offset" << offset;
            }
        }
        startDownload(s, parts[1], offset);
    } else if (cmd == QLatin1String("UPLOAD")) {
        if (parts.size() < 3) {
            sendCmdResp(s, "500 Usage: UPLOAD filename filesize [offset]\r\n");
            return;
        }
        qint64 fileSize = parts[2].toLongLong();
        qint64 offset   = parts.size() > 3 ? parts[3].toLongLong() : 0;
        startUpload(s, parts[1], fileSize, offset);
    } else {
        sendCmdResp(s, QString("500 Unknown command: %1\r\n").arg(cmd));
    }
}

void UdpServer::handleHeartbeat(UdpSession* s, const Packet& pkt)
{
    Packet resp;
    resp.type = Type::HB_ACK;
    resp.ack  = pkt.seq;
    sendRaw(s->addr, s->port, resp.serialize());
}

void UdpServer::sendRaw(const QHostAddress& addr, quint16 port, const QByteArray& data)
{
    m_socket->writeDatagram(data, addr, port);
}

void UdpServer::sendAck(UdpSession* s, quint32 ackNum)
{
    Packet pkt;
    pkt.type   = Type::ACK;
    pkt.ack    = ackNum;
    pkt.window = SERVER_WINDOW;
    sendRaw(s->addr, s->port, pkt.serialize());
}

void UdpServer::sendCmdResp(UdpSession* s, const QString& resp)
{
    Packet pkt;
    pkt.type    = Type::CMD_RESP;
    pkt.payload = resp.toUtf8();
    sendRaw(s->addr, s->port, pkt.serialize());
}

void UdpServer::flushWriteBuf(UdpSession* s)
{
    if (s->writeBuf.isEmpty() || !s->file)
        return;
    s->file->write(s->writeBuf);
    s->file->flush();
    s->writeBuf.clear();

    QString partialKey = s->addr.toString() + QLatin1Char(':') + s->filename;
    m_partialUploads[partialKey] = s->file->pos();
}

void UdpServer::refillReadAhead(UdpSession* s)
{
    if (!s->file || s->file->atEnd())
        return;
    if (s->readAheadPos < s->readAheadBuf.size())
        return;  // still data in buffer
    s->readAheadBuf = s->file->read(READ_AHEAD_SIZE);
    s->readAheadPos = 0;
}

QByteArray UdpServer::readNextChunk(UdpSession* s)
{
    if (s->readAheadPos >= s->readAheadBuf.size())
        refillReadAhead(s);
    if (s->readAheadBuf.isEmpty())
        return {};

    int available = s->readAheadBuf.size() - s->readAheadPos;
    int take      = qMin(available, MAX_PAYLOAD);
    QByteArray chunk = s->readAheadBuf.mid(s->readAheadPos, take);
    s->readAheadPos += take;
    return chunk;
}

void UdpServer::startDownload(UdpSession* s, const QString& filename, qint64 offset)
{
    auto* f = new QFile(filename);
    if (!f->exists() || !f->open(QIODevice::ReadOnly)) {
        delete f;
        sendCmdResp(s, "404 File not found\r\n");
        return;
    }

    qint64 size = f->size();
    if (size > 0 && offset >= size) {
        delete f;
        sendCmdResp(s, "500 Invalid offset\r\n");
        return;
    }
    if (offset > 0)
        f->seek(offset);

    if (s->file) { s->file->close(); delete s->file; }
    s->file                = f;
    s->filename            = filename;
    s->fileSize            = size;
    s->sessionBytes        = 0;
    s->ackedBytes          = 0;
    s->downloadStartOffset = offset;
    s->sendBase            = 0;
    s->nextSeq             = 0;
    s->sendWnd.clear();
    s->readAheadBuf.clear();
    s->readAheadPos = 0;
    s->mode         = UdpSession::Mode::Downloading;
    s->transferTimer.start();

    QString dlKey = s->addr.toString() + QLatin1Char(':') + filename;
    m_partialDownloads[dlKey] = offset;

    refillReadAhead(s);

    sendCmdResp(s, QString("200 filesize=%1 offset=%2\r\n").arg(size).arg(offset));
    sendNextChunks(s);
}

void UdpServer::startUpload(UdpSession* s, const QString& filename,
                            qint64 fileSize, qint64 offset)
{
    QString partialKey = s->addr.toString() + QLatin1Char(':') + filename;

    if (offset == 0 && m_partialUploads.contains(partialKey))
        offset = m_partialUploads[partialKey];

    auto* f = new QFile(filename);
    QIODevice::OpenMode openMode = (offset > 0)
                                       ? QIODevice::ReadWrite
                                       : (QIODevice::WriteOnly | QIODevice::Truncate);

    if (!f->open(openMode)) {
        delete f;
        sendCmdResp(s, "500 Cannot open file for writing\r\n");
        return;
    }

    if (offset > 0)
        f->seek(offset);

    if (s->file) { s->file->close(); delete s->file; }
    s->file            = f;
    s->fileSize        = fileSize;
    s->sessionBytes    = 0;
    s->expectedSeq     = 0;
    s->ackCounter      = 0;
    s->recvBuf.clear();
    s->writeBuf.clear();
    s->eofFlagReceived = false;
    s->mode            = UdpSession::Mode::Uploading;
    s->filename        = filename;
    s->transferTimer.start();

    m_partialUploads[partialKey] = offset;
    sendCmdResp(s, QString("200 Ready offset=%1\r\n").arg(offset));
}

void UdpServer::sendNextChunks(UdpSession* s)
{
    if (s->mode != UdpSession::Mode::Downloading)
        return;

    qint64  now = QDateTime::currentMSecsSinceEpoch();
    quint32 wnd = static_cast<quint32>(
        qMin(static_cast<int>(s->remoteWnd), SERVER_WINDOW));

    bool fileExhausted = s->file
                         && s->file->atEnd()
                         && (s->readAheadPos >= s->readAheadBuf.size());

    while ((s->nextSeq - s->sendBase) < wnd && !fileExhausted) {
        if (s->readAheadPos >= s->readAheadBuf.size())
            refillReadAhead(s);

        QByteArray chunk = readNextChunk(s);
        if (chunk.isEmpty())
            break;

        fileExhausted = s->file->atEnd()
                        && (s->readAheadPos >= s->readAheadBuf.size());

        Packet pkt;
        pkt.type    = Type::DATA;
        pkt.seq     = s->nextSeq;
        pkt.window  = SERVER_WINDOW;
        pkt.payload = chunk;
        if (fileExhausted)
            pkt.flags = FLAG_EOF;

        QByteArray data = pkt.serialize();
        sendRaw(s->addr, s->port, data);

        PendingPacket pp;
        pp.data        = data;
        pp.sentAt      = now;
        pp.retries     = 0;
        pp.payloadSize = chunk.size();
        s->sendWnd[s->nextSeq] = pp;

        s->sessionBytes += chunk.size();
        s->nextSeq++;
    }
}

void UdpServer::finishUpload(UdpSession* s)
{
    flushWriteBuf(s);
    if (s->file)
        s->file->flush();

    qint64  elapsed = s->transferTimer.elapsed();
    QString br      = formatBitrate(s->sessionBytes, elapsed);

    qInfo() << "UDP Upload complete:" << s->filename
            << "bytes:" << s->sessionBytes << "bitrate:" << br;

    QString partialKey = s->addr.toString() + QLatin1Char(':') + s->filename;
    m_partialUploads.remove(partialKey);

    sendCmdResp(s, QString("226 Upload complete. Bytes: %1. %2\r\n")
                       .arg(s->sessionBytes).arg(br));

    if (s->file) { s->file->close(); delete s->file; s->file = nullptr; }
    s->mode = UdpSession::Mode::None;
    s->recvBuf.clear();
    s->writeBuf.clear();
}

void UdpServer::finishDownload(UdpSession* s)
{
    qint64  elapsed = s->transferTimer.elapsed();
    QString br      = formatBitrate(s->sessionBytes, elapsed);

    qInfo() << "UDP Download complete:" << (s->file ? s->file->fileName() : s->filename)
            << "bytes:" << s->sessionBytes << "bitrate:" << br;

    sendCmdResp(s, QString("226 Download complete. Bytes: %1. %2\r\n")
                       .arg(s->sessionBytes).arg(br));

    QString dlKey = s->addr.toString() + QLatin1Char(':') + s->filename;
    m_partialDownloads.remove(dlKey);

    if (s->file) { s->file->close(); delete s->file; s->file = nullptr; }
    s->mode = UdpSession::Mode::None;
    s->sendWnd.clear();
    s->readAheadBuf.clear();
}

void UdpServer::onTimer()
{
    qint64      now      = QDateTime::currentMSecsSinceEpoch();
    QStringList toRemove;

    for (auto it = m_sessions.begin(); it != m_sessions.end(); ++it) {
        UdpSession* s = it.value();

        if (s->lastActivity.elapsed() > CONN_TIMEOUT_MS) {
            qWarning() << "UDP: Session timeout:" << it.key();
            toRemove.append(it.key());
            continue;
        }

        if (s->mode != UdpSession::Mode::Downloading || s->sendWnd.isEmpty())
            continue;

        bool anyMaxRetries = false;
        for (auto& entry : s->sendWnd) {
            if (now - entry.sentAt < RETRANSMIT_MS)
                continue;
            if (entry.retries >= MAX_RETRIES) {
                anyMaxRetries = true;
                break;
            }
            sendRaw(s->addr, s->port, entry.data);
            entry.sentAt = now;
            entry.retries++;
        }

        if (anyMaxRetries) {
            qWarning() << "UDP: Max retries, dropping session" << it.key();
            toRemove.append(it.key());
        }
    }

    for (const QString& k : toRemove)
        removeSession(k);
}

QString UdpServer::formatBitrate(qint64 bytes, qint64 ms) const
{
    if (ms == 0) return QStringLiteral("N/A");
    double bps = (bytes * 8.0) / (ms / 1000.0);
    if (bps >= 1e9) return QString("%1 Gbps").arg(bps / 1e9, 0, 'f', 2);
    if (bps >= 1e6) return QString("%1 Mbps").arg(bps / 1e6, 0, 'f', 2);
    if (bps >= 1e3) return QString("%1 Kbps").arg(bps / 1e3, 0, 'f', 2);
    return QString("%1 bps").arg(bps, 0, 'f', 0);
}
