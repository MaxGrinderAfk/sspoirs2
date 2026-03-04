#include "tcpserver.h"
#include <QDebug>
#include <QDateTime>
#include <QStringList>
#include <vector>
#include <cerrno>

#ifdef Q_OS_WIN
#  include <mstcpip.h>
#  define poll(fds, n, t)  WSAPoll((fds), (n), (t))
#  define POLL_IN          POLLRDNORM
#  define POLL_OUT         POLLWRNORM
#  define sock_write(f,b,n) send((f), (b), (n), 0)
#  define sock_read(f,b,n)  recv((f), (b), (n), 0)
#  define sock_close        closesocket
#  define WOULD_BLOCK()    (WSAGetLastError() == WSAEWOULDBLOCK)
#else
#  include <poll.h>
#  include <sys/socket.h>
#  include <netinet/in.h>
#  include <arpa/inet.h>
#  include <netinet/tcp.h>
#  include <unistd.h>
#  include <fcntl.h>
#  define POLL_IN          POLLIN
#  define POLL_OUT         POLLOUT
#  define INVALID_SOCKET   (-1)
#  define sock_write(f,b,n) ::write((f), (b), (n))
#  define sock_read(f,b,n)  ::read((f), (b), (n))
#  define sock_close        ::close
#  define WOULD_BLOCK()    (errno == EAGAIN || errno == EWOULDBLOCK)
#endif

static void setNonBlocking(socket_t fd)
{
#ifdef Q_OS_WIN
    u_long mode = 1;
    ioctlsocket(fd, FIONBIO, &mode);
#else
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
#endif
}

static void applySocketOptions(socket_t fd)
{
#ifdef Q_OS_WIN
    DWORD yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE,
               reinterpret_cast<const char*>(&yes), sizeof(yes));
    DWORD nodelay = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY,
               reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));

    tcp_keepalive ka{};
    ka.onoff             = 1;
    ka.keepalivetime     = 30000;
    ka.keepaliveinterval = 5000;
    DWORD bytesRet = 0;
    WSAIoctl(fd, SIO_KEEPALIVE_VALS,
             &ka, sizeof(ka), nullptr, 0, &bytesRet, nullptr, nullptr);
#else
    int yes = 1;
    setsockopt(fd, SOL_SOCKET,   SO_KEEPALIVE, &yes, sizeof(yes));
    setsockopt(fd, IPPROTO_TCP,  TCP_NODELAY,  &yes, sizeof(yes));
#  ifdef Q_OS_LINUX
    int idle = 30, intvl = 5, cnt = 3;
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE,  &idle,  sizeof(idle));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT,   &cnt,   sizeof(cnt));
#  endif
#  ifdef Q_OS_MAC
    int idle = 30;
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPALIVE, &idle, sizeof(idle));
#  endif
#endif
}

TcpServer::TcpServer(quint16 port, QObject* parent)
    : QObject(parent)
    , m_serverFd(INVALID_FD)
    , m_port(port)
    , m_running(false)
    , m_timer(new QTimer(this))
{
    connect(m_timer, &QTimer::timeout, this, &TcpServer::pollAndProcess);
}

TcpServer::~TcpServer()
{
    stop();
}

bool TcpServer::start()
{
#ifdef Q_OS_WIN
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif

    m_serverFd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (m_serverFd == INVALID_FD) {
        qCritical() << "TCP: socket() failed";
        return false;
    }

    int reuse = 1;
#ifdef Q_OS_WIN
    setsockopt(m_serverFd, SOL_SOCKET, SO_REUSEADDR,
               reinterpret_cast<const char*>(&reuse), sizeof(reuse));
#else
    setsockopt(m_serverFd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
#endif

    setNonBlocking(m_serverFd);

    sockaddr_in addr{};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port        = htons(m_port);

    if (::bind(m_serverFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        qCritical() << "TCP: bind() failed";
        sock_close(m_serverFd);
        m_serverFd = INVALID_FD;
        return false;
    }

    if (::listen(m_serverFd, SOMAXCONN) != 0) {
        qCritical() << "TCP: listen() failed";
        sock_close(m_serverFd);
        m_serverFd = INVALID_FD;
        return false;
    }

    m_running = true;
    m_timer->start(POLL_INTERVAL);
    qInfo() << "TCP server started on port" << m_port;
    return true;
}

void TcpServer::stop()
{
    m_timer->stop();
    for (TcpClient* c : m_clients) {
        sock_close(c->fd);
        delete c;
    }
    m_clients.clear();

    if (m_serverFd != INVALID_FD) {
        sock_close(m_serverFd);
        m_serverFd = INVALID_FD;
    }
    m_running = false;
}

bool TcpServer::isRunning() const
{
    return m_running;
}

void TcpServer::pollAndProcess()
{
    std::vector<pollfd> fds;
    fds.reserve(1 + static_cast<size_t>(m_clients.size()));

    pollfd srv{};
    srv.fd     = m_serverFd;
    srv.events = POLL_IN;
    fds.push_back(srv);

    for (auto it = m_clients.cbegin(); it != m_clients.cend(); ++it) {
        TcpClient* c = it.value();
        pollfd pf{};
        pf.fd     = it.key();
        pf.events = POLL_IN;
        if (!c->outBuf.isEmpty() || c->mode == TcpClient::Mode::Downloading)
            pf.events |= POLL_OUT;
        fds.push_back(pf);
    }

    int ret = ::poll(fds.data(), static_cast<int>(fds.size()), 0);
    if (ret < 0)
        return;

    if (fds[0].revents & POLL_IN)
        acceptNew();

    std::vector<socket_t> toRead, toWrite, toRemove;
    for (size_t i = 1; i < fds.size(); ++i) {
        socket_t fd = fds[i].fd;
        if (fds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            toRemove.push_back(fd);
        } else {
            if (fds[i].revents & POLL_IN)  toRead.push_back(fd);
            if (fds[i].revents & POLL_OUT) toWrite.push_back(fd);
        }
    }

    for (socket_t fd : toRemove)
        removeClient(fd);

    for (socket_t fd : toRead) {
        if (m_clients.contains(fd))
            readClient(m_clients[fd]);
    }
    for (socket_t fd : toWrite) {
        if (m_clients.contains(fd))
            writeClient(m_clients[fd]);
    }

    for (auto it = m_clients.begin(); it != m_clients.end(); ) {
        if (it.value()->lastActivity.elapsed() > KEEPALIVE_MS) {
            qWarning() << "TCP: client timeout fd:" << it.key();
            socket_t fd = it.key();
            ++it;
            removeClient(fd);
        } else {
            ++it;
        }
    }
}

void TcpServer::acceptNew()
{
    sockaddr_in caddr{};
    socklen_t   clen = sizeof(caddr);
    socket_t    cfd  = ::accept(m_serverFd,
                            reinterpret_cast<sockaddr*>(&caddr), &clen);
    if (cfd == INVALID_FD)
        return;

    setNonBlocking(cfd);
    applySocketOptions(cfd);

    char ipbuf[INET6_ADDRSTRLEN] = {};
    if (caddr.sin_family == AF_INET)
        inet_ntop(AF_INET, &caddr.sin_addr, ipbuf, sizeof(ipbuf));

    TcpClient* c = new TcpClient();
    c->fd       = cfd;
    c->peerAddr = QString::fromLatin1(ipbuf);
    c->peerPort = ntohs(caddr.sin_port);
    c->lastActivity.start();
    m_clients.insert(cfd, c);

    queueResponse(c, "220 Welcome to TCP Server\r\n");
    qInfo() << "TCP: new client fd:" << cfd;
}

void TcpServer::readClient(TcpClient* c)
{
    char buf[65536];
    auto n = sock_read(c->fd, buf, sizeof(buf));

    if (n <= 0) {
        if (n < 0 && WOULD_BLOCK())
            return;
        removeClient(c->fd);
        return;
    }

    c->lastActivity.restart();
    c->inBuf.append(buf, static_cast<int>(n));

    if (c->mode == TcpClient::Mode::Uploading) {
        processUploadData(c);
        return;
    }

    while (true) {
        int pos = c->inBuf.indexOf('\n');
        if (pos == -1)
            break;

        QByteArray line = c->inBuf.left(pos);

        bool isBinary = false;
        for (int i = 0; i < line.size(); ++i) {
            unsigned char b = static_cast<unsigned char>(line.at(i));
            if (b < 0x09 || (b > 0x0D && b < 0x20) || b > 0x7E) {
                isBinary = true;
                break;
            }
        }
        if (isBinary) {
            qWarning() << "TCP: binary data in command buffer, discarding" << line.size() << "bytes";
            c->inBuf.clear();
            return;
        }

        c->inBuf.remove(0, pos + 1);
        if (line.endsWith('\r'))
            line.chop(1);

        QString cmd = QString::fromUtf8(line).trimmed();
        if (cmd.isEmpty())
            continue;

        processLine(c, cmd);

        if (!m_clients.contains(c->fd))
            return;
    }
}

void TcpServer::processLine(TcpClient* c, const QString& line)
{
    QStringList parts = line.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (parts.isEmpty())
        return;

    QString     cmd  = parts[0].toUpper();
    QStringList args = parts.mid(1);

    if (cmd == QLatin1String("ECHO")) {
        queueResponse(c, "200 " + args.join(QLatin1Char(' ')) + "\r\n");

    } else if (cmd == QLatin1String("TIME")) {
        queueResponse(c,
                      "200 " + QDateTime::currentDateTime().toString("yyyy-MM-dd HH:mm:ss") + "\r\n");

    } else if (cmd == QLatin1String("CLOSE") ||
               cmd == QLatin1String("EXIT")  ||
               cmd == QLatin1String("QUIT")) {
        queueResponse(c, "221 Goodbye\r\n");
        removeClient(c->fd);

    } else if (cmd == QLatin1String("UPLOAD")) {
        if (args.size() < 2) {
            queueResponse(c, "500 Usage: UPLOAD filename size [offset]\r\n");
            return;
        }
        bool   ok;
        qint64 size   = args[1].toLongLong(&ok);
        if (!ok || size <= 0) { queueResponse(c, "500 Invalid size\r\n"); return; }

        qint64 offset = (args.size() > 2) ? args[2].toLongLong() : 0;

        c->filename = args[0];

        if (offset == 0) {
            QString key = partialKey(c);
            if (m_partialUploads.contains(key))
                offset = m_partialUploads[key];
        }

        c->file = new QFile(c->filename);
        QIODevice::OpenMode openMode = (offset > 0)
                                           ? QIODevice::ReadWrite
                                           : (QIODevice::WriteOnly | QIODevice::Truncate);

        if (!c->file->open(openMode)) {
            delete c->file; c->file = nullptr;
            queueResponse(c, "500 Cannot open file for writing\r\n");
            return;
        }
        if (offset > 0)
            c->file->seek(offset);

        c->mode             = TcpClient::Mode::Uploading;
        c->totalFileSize    = size;
        c->expectedBytes    = size - offset;
        c->transferredBytes = 0;
        c->transferTimer.start();

        m_partialUploads[partialKey(c)] = offset;

        queueResponse(c, QString("200 Ready to receive %1 (%2 bytes) from offset %3\r\n")
                             .arg(c->filename).arg(size).arg(offset));

    } else if (cmd == QLatin1String("DOWNLOAD")) {
        if (args.isEmpty()) {
            queueResponse(c, "500 Usage: DOWNLOAD filename [offset]\r\n");
            return;
        }
        qint64 offset = (args.size() > 1) ? args[1].toLongLong() : 0;

        c->filename = args[0];

        if (offset == 0) {
            QString key = partialKey(c);
            if (m_partialDownloads.contains(key)) {
                offset = m_partialDownloads[key];
                qInfo() << "TCP: auto-resuming download of" << c->filename
                        << "from offset" << offset;
            }
        }

        c->file = new QFile(c->filename);
        if (!c->file->exists() || !c->file->open(QIODevice::ReadOnly)) {
            delete c->file; c->file = nullptr;
            queueResponse(c, "404 File not found\r\n");
            return;
        }
        qint64 fileSize = c->file->size();
        if (offset >= fileSize) {
            c->file->close(); delete c->file; c->file = nullptr;
            m_partialDownloads.remove(partialKey(c));
            queueResponse(c, "500 Offset out of range\r\n");
            return;
        }
        if (offset > 0)
            c->file->seek(offset);

        c->mode             = TcpClient::Mode::Downloading;
        c->expectedBytes    = fileSize - offset;
        c->totalFileSize    = fileSize;
        c->transferredBytes = 0;
        c->transferTimer.start();

        m_partialDownloads[partialKey(c)] = offset;

        queueResponse(c, QString("200 Sending %1 from offset %2 size %3\r\n")
                             .arg(c->filename).arg(offset).arg(fileSize));
        sendChunk(c);

    } else {
        queueResponse(c, "500 Unknown command: " + cmd + "\r\n");
    }
}

void TcpServer::processUploadData(TcpClient* c)
{
    if (c->inBuf.isEmpty() || !c->file)
        return;

    qint64 remaining = c->expectedBytes - c->transferredBytes;
    int    take      = static_cast<int>(qMin(static_cast<qint64>(c->inBuf.size()), remaining));

    QByteArray data = c->inBuf.left(take);
    c->inBuf.remove(0, take);

    qint64 written = c->file->write(data);
    if (written < 0) {
        qWarning() << "TCP: file write error:" << c->file->errorString();
        removeClient(c->fd);
        return;
    }
    c->file->flush();
    c->transferredBytes += written;

    m_partialUploads[partialKey(c)] = c->totalFileSize - c->expectedBytes + c->transferredBytes;

    if (c->transferredBytes >= c->expectedBytes)
        finishUpload(c);
}

void TcpServer::writeClient(TcpClient* c)
{
    if (c->mode == TcpClient::Mode::Downloading &&
        c->outBuf.size() < CHUNK_SIZE * 2)
    {
        sendChunk(c);
    }

    if (c->outBuf.isEmpty())
        return;

    auto n = sock_write(c->fd, c->outBuf.constData(), c->outBuf.size());

    if (n > 0) {
        c->outBuf.remove(0, static_cast<int>(n));
        c->lastActivity.restart();
    } else if (n < 0 && !WOULD_BLOCK()) {
        removeClient(c->fd);
    }
}

void TcpServer::sendChunk(TcpClient* c)
{
    if (!c->file || c->mode != TcpClient::Mode::Downloading)
        return;

    if (c->file->atEnd()) {
        finishDownload(c);
        return;
    }

    QByteArray chunk = c->file->read(CHUNK_SIZE);
    if (chunk.isEmpty())
        return;

    c->outBuf.append(chunk);
    c->transferredBytes += chunk.size();

    qint64 currentOffset = (c->totalFileSize - c->expectedBytes) + c->transferredBytes;
    m_partialDownloads[partialKey(c)] = currentOffset;
}

void TcpServer::finishDownload(TcpClient* c)
{
    qint64  elapsed = c->transferTimer.elapsed();
    QString br      = formatBitrate(c->transferredBytes, elapsed);

    qInfo() << "TCP Download complete:" << c->filename << br;
    queueResponse(c, QString("\r\n226 Transfer complete. %1\r\n").arg(br));

    m_partialDownloads.remove(partialKey(c));

    c->file->close();
    delete c->file;
    c->file = nullptr;
    c->mode = TcpClient::Mode::None;
}

void TcpServer::finishUpload(TcpClient* c)
{
    qint64  elapsed = c->transferTimer.elapsed();
    QString br      = formatBitrate(c->transferredBytes, elapsed);

    qInfo() << "TCP Upload complete:" << c->filename << br;
    queueResponse(c, QString("226 Upload complete. Bytes: %1. %2\r\n")
                         .arg(c->transferredBytes).arg(br));

    m_partialUploads.remove(partialKey(c));

    c->file->close();
    delete c->file;
    c->file = nullptr;
    c->mode = TcpClient::Mode::None;
    c->inBuf.clear();
}

void TcpServer::queueResponse(TcpClient* c, const QString& msg)
{
    c->outBuf.append(msg.toUtf8());
}

QString TcpServer::partialKey(TcpClient* c) const
{
    return c->peerAddr + QLatin1Char(':') + c->filename;
}

void TcpServer::removeClient(socket_t fd)
{
    TcpClient* c = m_clients.take(fd);
    if (c) {
        qInfo() << "TCP: client removed fd:" << fd;
        sock_close(fd);
        delete c;
    }
}

QString TcpServer::formatBitrate(qint64 bytes, qint64 ms)
{
    if (ms == 0) return QStringLiteral("N/A");
    double bps = (bytes * 8.0) / (ms / 1000.0);
    if (bps >= 1e9) return QString("%1 Gbps").arg(bps / 1e9, 0, 'f', 2);
    if (bps >= 1e6) return QString("%1 Mbps").arg(bps / 1e6, 0, 'f', 2);
    if (bps >= 1e3) return QString("%1 Kbps").arg(bps / 1e3, 0, 'f', 2);
    return QString("%1 bps").arg(bps, 0, 'f', 0);
}
