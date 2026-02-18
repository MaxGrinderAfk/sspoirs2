#ifndef UDPPROTOCOL_H
#define UDPPROTOCOL_H

#include <QByteArray>
#include <QDataStream>
#include <QIODevice>
#include <QtGlobal>

namespace UdpProto {

static const quint32 MAGIC            = 0x52554450U;
static const int     HEADER_SIZE      = 20;
static const int     MAX_PAYLOAD      = 32768;
static const int     SERVER_WINDOW    = 256;
static const int     DEFAULT_WINDOW   = 256;
static const int     RETRANSMIT_MS    = 300;
static const int     MAX_RETRIES      = 15;
static const int     HB_INTERVAL_MS   = 5000;
static const int     CONN_TIMEOUT_MS  = 30000;
static const int     TIMER_INTERVAL   = 50;
static const int     WRITE_BUF_SIZE   = 1024 * 1024;
static const int     READ_AHEAD_SIZE  = 8 * 1024 * 1024;
static const int     ACK_BATCH        = 8;

enum class Type : quint8 {
    SYN      = 0x01,
    SYN_ACK  = 0x02,
    FIN      = 0x03,
    FIN_ACK  = 0x04,
    DATA     = 0x05,
    ACK      = 0x06,
    CMD      = 0x07,
    CMD_RESP = 0x08,
    HB       = 0x09,
    HB_ACK   = 0x0A,
};

static const quint8 FLAG_EOF = 0x01;

struct Packet {
    quint32    magic  = MAGIC;
    Type       type   = Type::SYN;
    quint8     flags  = 0;
    quint16    window = DEFAULT_WINDOW;
    quint32    seq    = 0;
    quint32    ack    = 0;
    QByteArray payload;

    QByteArray serialize() const {
        QByteArray buf;
        buf.reserve(HEADER_SIZE + payload.size());
        QDataStream ds(&buf, QIODevice::WriteOnly);
        ds.setByteOrder(QDataStream::BigEndian);
        ds << magic
           << static_cast<quint8>(type)
           << flags
           << window
           << seq
           << ack
           << static_cast<quint32>(payload.size());
        buf.append(payload);
        return buf;
    }

    static bool parse(const QByteArray& data, Packet& out) {
        if (data.size() < HEADER_SIZE) return false;
        QDataStream ds(data);
        ds.setByteOrder(QDataStream::BigEndian);
        quint8  t;
        quint32 len;
        ds >> out.magic >> t >> out.flags >> out.window
            >> out.seq   >> out.ack >> len;
        if (out.magic != MAGIC) return false;
        out.type    = static_cast<Type>(t);
        out.payload = data.mid(HEADER_SIZE, static_cast<int>(len));
        return true;
    }
};

}

#endif
