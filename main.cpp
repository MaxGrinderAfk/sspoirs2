#include <QCoreApplication>
#include <QCommandLineParser>
#include <QDebug>
#include "tcpserver.h"
#include "udpserver.h"

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName("TCP/UDP Server");
    QCoreApplication::setApplicationVersion("2.0");

    QCommandLineParser parser;
    parser.setApplicationDescription("TCP/UDP Server with file transfer and sliding window");
    parser.addHelpOption();
    parser.addVersionOption();

    QCommandLineOption portOption(QStringList() << "p" << "port",
                                  "Base port (TCP and UDP share this port, default: 8080)",
                                  "port", "8080");
    QCommandLineOption tcpOnlyOption("tcp-only",  "Run TCP server only");
    QCommandLineOption udpOnlyOption("udp-only",  "Run UDP server only");

    parser.addOption(portOption);
    parser.addOption(tcpOnlyOption);
    parser.addOption(udpOnlyOption);
    parser.process(app);

    bool ok;
    quint16 port = parser.value(portOption).toUShort(&ok);
    if (!ok || port == 0) {
        qCritical() << "Invalid port number";
        return 1;
    }

    bool runTcp = !parser.isSet(udpOnlyOption);
    bool runUdp = !parser.isSet(tcpOnlyOption);

    TcpServer* tcpServer = nullptr;
    UdpServer* udpServer = nullptr;

    if (runTcp) {
        tcpServer = new TcpServer(port, &app);
        if (!tcpServer->start()) {
            qCritical() << "Failed to start TCP server";
            return 1;
        }
    }

    if (runUdp) {
        udpServer = new UdpServer(port, &app);
        if (!udpServer->start()) {
            qCritical() << "Failed to start UDP server";
            return 1;
        }
    }

    qInfo() << "=== Server ready ===";
    if (runTcp) qInfo() << "  TCP port:" << port;
    if (runUdp) qInfo() << "  UDP port:" << port;
    qInfo() << "";
    qInfo() << "Commands:";
    qInfo() << "  ECHO <message>";
    qInfo() << "  TIME";
    // qInfo() << "  UPLOAD filename filesize [offset]";
    // qInfo() << "  DOWNLOAD filename [offset]";
    qInfo() << "  CLOSE / EXIT / QUIT";
    qInfo() << "";
    qInfo() << "UDP chunk size:" << UdpProto::MAX_PAYLOAD << "bytes";
    qInfo() << "UDP window size:" << UdpProto::DEFAULT_WINDOW << "packets";

    return app.exec();
}
