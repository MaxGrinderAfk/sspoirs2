QT += core network
QT -= gui

CONFIG += c++17 console
CONFIG -= app_bundle

SOURCES += \
    main.cpp \
    tcpserver.cpp \
    clienthandler.cpp \
    commandprocessor.cpp \
    filetransfer.cpp

HEADERS += \
    tcpserver.h \
    clienthandler.h \
    commandprocessor.h \
    filetransfer.h

unix {
    target.path = /usr/local/bin
    INSTALLS += target
}
