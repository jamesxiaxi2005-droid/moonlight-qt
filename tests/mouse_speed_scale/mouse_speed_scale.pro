QT += core
QT -= gui
CONFIG += c++17 console
CONFIG -= app_bundle

TARGET = mouse_speed_scale
TEMPLATE = app

INCLUDEPATH += \
    $$PWD/../../app

SOURCES += \
    main.cpp

HEADERS += \
    ../../app/streaming/input/mousespeedscaler.h
