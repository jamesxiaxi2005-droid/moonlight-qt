QT += core gui network
CONFIG += c++17
CONFIG -= app_bundle

TARGET = moonlight-clipboard-helper
TEMPLATE = app

include(../globaldefs.pri)

INCLUDEPATH += $$PWD/../app

SOURCES += \
    main.cpp \
    ../app/streaming/clipboardipc.cpp \
    ../app/streaming/clipboardsync.cpp \
    ../app/streaming/fileofferreceiver.cpp \
    ../app/streaming/filepullresponder.cpp \
    ../app/streaming/fileoffersender.cpp \
    ../app/streaming/clipboardfilesreceiver.cpp

macx:SOURCES += macos.mm

HEADERS += \
    clipboardhelperthreading.h \
    ../app/streaming/clipboardipc.h \
    ../app/streaming/clipboardlogging.h \
    ../app/streaming/clipboardsync.h \
    ../app/streaming/fileofferreceiver.h \
    ../app/streaming/filepullresponder.h \
    ../app/streaming/fileoffersender.h \
    ../app/streaming/clipboardfilesreceiver.h

unix:!macx {
    isEmpty(PREFIX) {
        PREFIX = /usr/local
    }
    isEmpty(BINDIR) {
        BINDIR = bin
    }

    target.path = $$PREFIX/$$BINDIR/
    INSTALLS += target
}
