QT += core gui network
CONFIG += c++17 console
CONFIG -= app_bundle

TARGET = clipboard_payload_routing
TEMPLATE = app

INCLUDEPATH += \
    $$PWD/../../app

SOURCES += \
    main.cpp \
    ../../app/streaming/clipboardsync.cpp

macx:SOURCES += ../../clipboard-helper/macos.mm

HEADERS += \
    ../../app/streaming/clipboardlogging.h \
    ../../app/streaming/clipboardsync.h

SOURCES += regression.cpp ../../app/streaming/clipboardipc.cpp
HEADERS += ../../app/streaming/clipboardipc.h
SOURCES += fileoffer.cpp ../../app/streaming/fileofferreceiver.cpp
HEADERS += ../../app/streaming/fileofferreceiver.h
SOURCES += offer_sender_test.cpp ../../app/streaming/fileoffersender.cpp
HEADERS += ../../app/streaming/fileoffersender.h
# The responder answers chunk requests through TransferChunkDevice, so that
# unit has to be linked here too; without it this test dies at link time with an
# unresolved constructor and the whole job reports failure.
SOURCES += filepull.cpp ../../app/streaming/filepullresponder.cpp \
    ../../app/streaming/transferchunkdevice.cpp \
    ../../app/streaming/transferthrottle.cpp
HEADERS += ../../app/streaming/filepullresponder.h \
    ../../app/streaming/transferchunkdevice.h \
    ../../app/streaming/transferthrottle.h
SOURCES += filecopy.cpp ../../app/streaming/clipboardfilesreceiver.cpp
HEADERS += ../../app/streaming/clipboardfilesreceiver.h
RESOURCES += fixtures.qrc
