QT += core quick network quickcontrols2 svg widgets gui-private
!config_SL: QT += multimedia
CONFIG += c++17

unix:!macx {
    TARGET = moonlight
} else {
    # On macOS, this is the name displayed in the global menu bar
    TARGET = Moonlight
}

include(../globaldefs.pri)

win32 {
    VERSION_PYTHON = python
} else {
    VERSION_PYTHON = python3
}

VERSION_SCRIPT = $$shell_quote($$PWD/../scripts/derive-version.py)
VERSION_SOURCE_ROOT = $$shell_quote($$PWD/..)
MOONLIGHT_VERSION = $$system($$VERSION_PYTHON $$VERSION_SCRIPT --source-root $$VERSION_SOURCE_ROOT --field display, lines, VERSION_STATUS)
!equals(VERSION_STATUS, 0): error("Cannot derive Moonlight display version")
MOONLIGHT_NUMERIC_VERSION = $$system($$VERSION_PYTHON $$VERSION_SCRIPT --source-root $$VERSION_SOURCE_ROOT --field numeric, lines, NUMERIC_VERSION_STATUS)
!equals(NUMERIC_VERSION_STATUS, 0): error("Cannot derive Moonlight numeric version")

isEmpty(MOONLIGHT_VERSION): MOONLIGHT_VERSION = $$cat(version.txt)
isEmpty(MOONLIGHT_NUMERIC_VERSION): MOONLIGHT_NUMERIC_VERSION = $$cat(version.txt)

CI_UPDATE_BUILD = $$(GITHUB_ACTIONS)
UPDATE_REPOSITORY_SCRIPT = $$shell_quote($$PWD/../scripts/resolve-update-repository.py)
UPDATE_REPOSITORY_ENV = $$(MOONLIGHT_UPDATE_REPOSITORY)
!isEmpty(UPDATE_REPOSITORY_ENV): UPDATE_REPOSITORY = $$UPDATE_REPOSITORY_ENV
isEmpty(UPDATE_REPOSITORY) {
    UPDATE_REPOSITORY = $$system($$VERSION_PYTHON $$UPDATE_REPOSITORY_SCRIPT)
}
!contains(UPDATE_REPOSITORY, "^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$") {
    error("UPDATE_REPOSITORY must be a GitHub owner/repository")
}
DEFINES += UPDATE_REPOSITORY=\\\"$$UPDATE_REPOSITORY\\\"
UPDATE_BUILD_IS_RELEASE = 0
equals(CI_UPDATE_BUILD, true):!contains(MOONLIGHT_VERSION, dirty) {
    UPDATE_BUILD_IS_RELEASE = 1
}
DEFINES += UPDATE_BUILD_IS_RELEASE=$$UPDATE_BUILD_IS_RELEASE
UPDATE_DISABLE_AUTOMATIC_UPDATES = $$(MOONLIGHT_DISABLE_AUTOMATIC_UPDATES)
isEmpty(UPDATE_DISABLE_AUTOMATIC_UPDATES): UPDATE_DISABLE_AUTOMATIC_UPDATES = 0
DEFINES += UPDATE_DISABLE_AUTOMATIC_UPDATES=$$UPDATE_DISABLE_AUTOMATIC_UPDATES

# Precompile QML files to avoid writing qmlcache on portable versions.
# Since this binds the app against the Qt runtime version, we will only
# do this for Windows and Mac (when disable-prebuilts is not defined),
# since they always ship with the matching build of the Qt runtime.
!disable-prebuilts {
    win32|macx {
        CONFIG(release, debug|release) {
            CONFIG += qtquickcompiler
        }
    }
}

TEMPLATE = app
SOURCES += hangwatchdog.cpp
HEADERS += hangwatchdog.h windowslogappend.h

include(../file-mapping/file-mapping.pri)

# The following define makes your compiler emit warnings if you use
# any feature of Qt which has been marked as deprecated (the exact warnings
# depend on your compiler). Please consult the documentation of the
# deprecated API in order to know how to port your code away from it.
DEFINES += QT_DEPRECATED_WARNINGS

# You can also make your code fail to compile if you use deprecated APIs.
# In order to do so, uncomment the following line.
# You can also select to disable deprecated APIs only up to a certain version of Qt.
DEFINES += QT_DISABLE_DEPRECATED_BEFORE=0x060000    # disables all the APIs deprecated before Qt 6.0.0

win32 {
    !exists($$PWD/../libs/windows) {
        error("Missing dependencies. Please run 'powershell .\setup-deps.ps1' to fetch prebuilt libraries.")
    }

    contains(QT_ARCH, x86_64) {
        LIBS += -L$$PWD/../libs/windows/lib/x64
        INCLUDEPATH += $$PWD/../libs/windows/include/x64 $$PWD/../libs/windows/include/x64/SDL2
    }
    contains(QT_ARCH, arm64) {
        LIBS += -L$$PWD/../libs/windows/lib/arm64
        INCLUDEPATH += $$PWD/../libs/windows/include/arm64 $$PWD/../libs/windows/include/arm64/SDL2
    }

    INCLUDEPATH += $$PWD/../libs/windows/include
    LIBS += ws2_32.lib winmm.lib dxva2.lib ole32.lib uuid.lib gdi32.lib user32.lib d3d9.lib dwmapi.lib dbghelp.lib advapi32.lib shell32.lib
}
macx:!disable-prebuilts {
    !exists($$PWD/../libs/mac) {
        error("Missing dependencies. Please run 'python3 setup-deps.py' to fetch prebuilt libraries.")
    }

    INCLUDEPATH += $$PWD/../libs/mac/include $$PWD/../libs/mac/include/SDL2
    LIBS += -L$$PWD/../libs/mac/lib
}

unix:if(!macx|disable-prebuilts) {
    CONFIG += link_pkgconfig
    PKGCONFIG += openssl sdl2 SDL2_ttf

    # We have our own optimized libopus.a for Steam Link
    if(!config_SL|disable-prebuilts) {
        PKGCONFIG += opus
    }

    # Desktop overlay event monitors are independent of the video decoder.
    # Keep these checks outside !disable-ffmpeg so software-only builds can
    # still avoid polling Qt while the floating button is idle.
    linux:!config_SL {
        !disable-x11:packagesExist(xcb) {
            DEFINES += HAVE_XCB_DISPLAY_MONITOR
            PKGCONFIG += xcb
        }
    }

    !disable-ffmpeg {
        packagesExist(libavcodec) {
            PKGCONFIG += libavcodec libavutil libswscale
            CONFIG += ffmpeg

            !disable-libva {
                packagesExist(libva) {
                    !disable-x11 {
                        packagesExist(libva-x11) {
                            CONFIG += libva-x11
                        }
                    }
                    !disable-wayland {
                        packagesExist(libva-wayland) {
                            CONFIG += libva-wayland
                        }
                    }
                    !disable-libdrm {
                        packagesExist(libva-drm) {
                            CONFIG += libva-drm
                        }
                    }
                    CONFIG += libva
                }
            }

            !disable-libvdpau {
                packagesExist(vdpau) {
                    CONFIG += libvdpau
                }
            }

            !disable-mmal {
                packagesExist(mmal) {
                    PKGCONFIG += mmal
                    CONFIG += mmal
                }
            }

            !disable-libdrm {
                packagesExist(libdrm) {
                    PKGCONFIG += libdrm
                    CONFIG += libdrm
                }
            }

            # Disabled by default due to reliability issues. See #1314.
            # CUDA interop is superseded by VDPAU and Vulkan Video.
            enable-cuda {
                packagesExist(ffnvcodec) {
                    PKGCONFIG += ffnvcodec
                    CONFIG += cuda
                }
            }

            !disable-libplacebo {
                packagesExist(libplacebo) {
                    PKGCONFIG += libplacebo
                    CONFIG += libplacebo
                }
            }
        }

        !disable-wayland {
            packagesExist(wayland-client) {
                CONFIG += wayland
                PKGCONFIG += wayland-client
            }
        }

        !disable-x11 {
            packagesExist(x11) {
                DEFINES += HAS_X11
                PKGCONFIG += x11
            }
        }
    }
}
win32 {
    LIBS += -llibssl -llibcrypto -lSDL2 -lSDL2_ttf -lavcodec -lavutil -lswscale -lopus -ldxgi -ld3d11 -llibplacebo
    CONFIG += ffmpeg libplacebo
}
win32:!winrt {
    DEFINES += HAVE_WINDOWS_RAW_TOUCHPAD HAVE_WINDOWS_PEN_INPUT HAVE_PHYSICAL_DS5_HAPTICS
    LIBS += -lhid
    SOURCES += \
        streaming/input/wintouchpad.cpp \
        streaming/input/winpen.cpp
    HEADERS += streaming/input/wintouchpad.h

    CONFIG += discord-rpc
}

# Developer-only streaming diagnostics. The implementation and menu entries are
# omitted unless the build environment explicitly enables them.
MOONLIGHT_FUNCTION_TESTS_ENABLED = $$(MOONLIGHT_ENABLE_FUNCTION_TESTS)
win32:!winrt:equals(MOONLIGHT_FUNCTION_TESTS_ENABLED, 1) {
    DEFINES += MOONLIGHT_ENABLE_FUNCTION_TESTS
    LIBS += comdlg32.lib
    SOURCES += \
        streaming/input/stylusreplay.cpp \
        streaming/input/stylusreplaytest.cpp \
        streaming/video/stylusreplaypanel.cpp
    HEADERS += \
        streaming/input/stylusreplay.h \
        streaming/input/stylusreplaytest.h \
        streaming/video/stylusreplaypanel.h
}

macx {
    DEFINES += HAVE_MACOS_NATIVE_TOUCHPAD HAVE_PHYSICAL_DS5_HAPTICS

    !disable-prebuilts {
        LIBS += -lssl.3 -lcrypto.3 -lavcodec.63 -lavutil.61 -lswscale.10 -lopus.0 -lSDL2 -lSDL2_ttf -lplacebo
        CONFIG += discord-rpc libplacebo
    }

    LIBS += -lobjc -framework VideoToolbox -framework AVFoundation -framework CoreVideo -framework CoreGraphics -framework CoreMedia -framework AppKit -framework UniformTypeIdentifiers -framework Metal -framework MetalFx -framework QuartzCore -framework GameController -framework CoreHaptics

    SOURCES += streaming/audio/dualsensehapticsmac.mm
    HEADERS += streaming/audio/dualsensehapticsmac.h

    # For libsoundio and the physical DualSense haptics endpoint
    LIBS += -framework CoreAudio -framework AudioUnit -framework AudioToolbox

    CONFIG += ffmpeg soundio
}

SOURCES += \
    backend/nvaddress.cpp \
    backend/nvapp.cpp \
    backend/supercmds.cpp \
    cli/pair.cpp \
    main.cpp \
    backend/computerseeker.cpp \
    backend/identitymanager.cpp \
    backend/nvcomputer.cpp \
    backend/nvhttp.cpp \
    backend/nvpairingmanager.cpp \
    backend/computermanager.cpp \
    backend/boxartmanager.cpp \
    backend/richpresencemanager.cpp \
    cli/commandlineparser.cpp \
    cli/listapps.cpp \
    cli/quitstream.cpp \
    cli/startstream.cpp \
    settings/compatfetcher.cpp \
    settings/devicelocalsettings.cpp \
    settings/mappingfetcher.cpp \
    settings/streamingpreferences.cpp \
    streaming/input/abstouch.cpp \
    streaming/input/cursorshapeclassifier.cpp \
    streaming/input/gamepad.cpp \
    streaming/input/input.cpp \
    streaming/input/keyboard.cpp \
    streaming/input/shortcuts.cpp \
    streaming/input/hostkeys.cpp \
    streaming/input/hostkeysender.cpp \
    streaming/input/mouse.cpp \
    streaming/input/touchpad.cpp \
    streaming/input/reltouch.cpp \
    streaming/session.cpp \
    streaming/sessionhostactions.cpp \
    streaming/sessionfiledrop.cpp \
    streaming/hostcommandrunner.cpp \
    streaming/filemappingclient.cpp \
    streaming/filemappingwebsocket.cpp \
    streaming/filemappingprotocoladapter.cpp \
    streaming/filemappingux.cpp \
    streaming/clipboardhelperclient.cpp \
    streaming/clipboardipc.cpp \
    streaming/audio/audio.cpp \
    streaming/audio/dualsensehaptics.cpp \
    streaming/audio/renderers/sdlaud.cpp \
    streaming/bandwidth.cpp \
    streaming/transferthrottle.cpp \
    streaming/transferqueue.cpp \
    streaming/transferchunkdevice.cpp \
    streaming/transferwindow.cpp \
    gui/computermodel.cpp \
    gui/shortcutmodel.cpp \
    gui/keymacromodel.cpp \
    gui/apppicker.cpp \
    gui/appmodel.cpp \
    streaming/sessionstatsrecording.cpp \
    streaming/stats/sessionstatsrecorder.cpp \
    streaming/stats/sessionsummary.cpp \
    streaming/stats/statsmath.cpp \
    streaming/stats/streamstatsmodel.cpp \
    streaming/stats/videostatsbridge.cpp \
    streaming/streamquality.cpp \
    streaming/streamutils.cpp \
    backend/autoupdatechecker.cpp \
    backend/portableupdateinstaller.cpp \
    path.cpp \
    settings/mappingmanager.cpp \
    gui/sdlgamepadkeynavigation.cpp \
    gui/windowplacement.cpp \
    gui/windowsdisplaygeometry.cpp \
    gui/windowswindowchrome.cpp \
    streaming/video/overlaymanager.cpp \
    streaming/video/overlaymenupanel.cpp \
    streaming/video/overlaymenugeometry.cpp \
    streaming/sessionoverlaymenu.cpp \
    settings/overlaymenusettings.cpp \
    streaming/video/overlaybuttonposition.cpp \
    streaming/video/overlaymenubutton.cpp \
    streaming/video/overlaytoast.cpp \
    streaming/video/taskbarprogress.cpp \
    streaming/video/overlaystatspreset.cpp \
    streaming/video/overlaystatslayout.cpp \
    streaming/video/overlaystatswindow.cpp \
    streaming/video/overlaystatsstrip.cpp \
    streaming/video/overlaystatstooltip.cpp \
    streaming/video/overlaystatscontroller.cpp \
    streaming/sessionstatsmenu.cpp \
    streaming/sessionstatsoverlay.cpp \
    settings/sessionstatssettings.cpp \
    settings/statsoverlaysettings.cpp \
    backend/systemproperties.cpp \
    backend/usbforwardingenvironment.cpp \
    backend/usbforwardingbackend.cpp \
    backend/usbforwardinglocalserver.cpp \
    backend/usbforwardingtunnel.cpp \
    wm.cpp \
    imageutils.cpp \
    pipwbackground.cpp \
    streaming/video/videoenhancement.cpp

HEADERS += \
    versionutils.h \
    backend/pairedcertificate.h \
    SDL_compat.h \
    backend/nvaddress.h \
    backend/nvapp.h \
    backend/supercmds.h \
    backend/usbforwardingenvironment.h \
    backend/usbforwardingbackend.h \
    backend/usbforwardinglocalserver.h \
    backend/usbforwardingtunnel.h \
    cli/pair.h \
    settings/compatfetcher.h \
    settings/devicelocalsettings.h \
    settings/mappingfetcher.h \
    streaming/video/videoenhancement.h \
    utils.h \
    backend/computerseeker.h \
    backend/identitymanager.h \
    backend/nvcomputer.h \
    backend/nvhttp.h \
    backend/usbforwardingcapability.h \
    backend/nvpairingmanager.h \
    backend/computermanager.h \
    backend/boxartmanager.h \
    backend/richpresencemanager.h \
    cli/commandlineparser.h \
    cli/listapps.h \
    cli/quitstream.h \
    cli/startstream.h \
    settings/streamingpreferences.h \
    streaming/input/cursorshapeclassifier.h \
    streaming/input/penhistory.h \
    streaming/input/input.h \
    streaming/input/gamepadsensorrate.h \
    streaming/input/keyboardstate.h \
    streaming/session.h \
    streaming/recoverybudget.h \
    streaming/videocallbacks.h \
    streaming/hostcommandrunner.h \
    streaming/filemappingclient.h \
    streaming/filemappingwebsocket.h \
    streaming/filemappingprotocoladapter.h \
    streaming/filemappingux.h \
    streaming/clipboardhelperclient.h \
    streaming/clipboardipc.h \
    streaming/audio/renderers/renderer.h \
    streaming/audio/dualsensehaptics.h \
    streaming/audio/dualsensehapticscalibration.h \
    streaming/audio/dualsensehapticsrouting.h \
    streaming/audio/dualsensehapticsstream.h \
    streaming/audio/dualsensehapticscontrol.h \
    streaming/audio/renderers/sdl.h \
    gui/computermodel.h \
    gui/shortcutmodel.h \
    gui/keymacromodel.h \
    gui/apppicker.h \
    streaming/input/shortcuts.h \
    streaming/input/mousereleasegesture.h \
    streaming/input/hostkeys.h \
    gui/appmodel.h \
    streaming/video/decoder.h \
    streaming/video/framegapclassifier.h \
    streaming/bandwidth.h \
    streaming/transferthrottle.h \
    streaming/transferqueue.h \
    streaming/transferchunkdevice.h \
    streaming/transferwindow.h \
    streaming/stats/sessionstatsrecorder.h \
    streaming/stats/sessionsummary.h \
    streaming/stats/statsmath.h \
    streaming/stats/statssnapshot.h \
    streaming/stats/streamstatsmodel.h \
    streaming/stats/videostatsbridge.h \
    streaming/streamquality.h \
    streaming/sunshineabrruntime.h \
    streaming/streamutils.h \
    backend/autoupdatechecker.h \
    backend/portableupdateinstaller.h \
    path.h \
    settings/mappingmanager.h \
    gui/sdlgamepadkeynavigation.h \
    gui/windowplacement.h \
    gui/windowsdisplaygeometry.h \
    gui/windowswindowchrome.h \
    streaming/video/overlaymanager.h \
    streaming/video/overlaymenupanel.h \
    streaming/video/overlaymenugeometry.h \
    settings/overlaymenusettings.h \
    streaming/video/overlaybuttonposition.h \
    streaming/video/overlayeventwakestate.h \
    streaming/video/overlaywindowpolicy.h \
    streaming/video/overlayrasterwindow.h \
    streaming/video/overlaymenubutton.h \
    streaming/video/overlaytoasteventstate.h \
    streaming/video/overlaytoast.h \
    streaming/video/taskbarprogress.h \
    streaming/video/overlaystatspreset.h \
    streaming/video/overlaystatslayout.h \
    streaming/video/overlaystatsfonts.h \
    streaming/video/overlaystatswindow.h \
    streaming/video/overlaystatstooltip.h \
    streaming/video/overlaystatscontroller.h \
    settings/sessionstatssettings.h \
    settings/statsoverlaysettings.h \
    backend/systemproperties.h \
    imageutils.h \
    pipwbackground.h \
    uifont.h

# PyroWave (experimental). The runtime is loaded at run time, never linked, so
# these files build on every platform. The Vulkan capability check and the
# decoder (pyrowavevulkan.cpp) compile only with HAVE_LIBPLACEBO_VULKAN, which
# provides the Vulkan headers and libplacebo.
SOURCES += \
    streaming/video/pyrowave/pyrowavecapabilities.cpp \
    streaming/video/pyrowave/pyrowavecolor.cpp \
    streaming/video/pyrowave/pyrowavehoststore.cpp \
    streaming/video/pyrowave/pyrowavepacing.cpp \
    streaming/video/pyrowave/pyrowavepreflightstore.cpp \
    streaming/video/pyrowave/pyrowaveruntime.cpp \
    streaming/video/pyrowave/pyrowavestatus.cpp \
    streaming/video/pyrowave/pyrowavevideodecoder.cpp \
    streaming/video/pyrowave/pyrowavevulkan.cpp
HEADERS += \
    streaming/video/pyrowave/pyrowaveabi.h \
    streaming/video/pyrowave/pyrowavecapabilities.h \
    streaming/video/pyrowave/pyrowavecolor.h \
    streaming/video/pyrowave/pyrowaveframefeed.h \
    streaming/video/pyrowave/pyrowavehoststore.h \
    streaming/video/pyrowave/pyrowavepacing.h \
    streaming/video/pyrowave/pyrowavepreflightstore.h \
    streaming/video/pyrowave/pyrowaveruntime.h \
    streaming/video/pyrowave/pyrowavestatus.h \
    streaming/video/pyrowave/pyrowavevideodecoder.h \
    streaming/video/pyrowave/pyrowavevulkan.h

# Conditional files for non-Steam Link builds
!config_SL: SOURCES += streaming/micstream.cpp
!config_SL: HEADERS += streaming/micstream.h
!config_SL: HEADERS += streaming/macpermissions.h
!config_SL:macx: SOURCES += streaming/macpermissions.mm
!config_SL:!macx: SOURCES += streaming/macpermissions_stub.cpp

# 把红绿灯沉到我们自己那条 bar 的中线上，顺带让 AppKit 的标题栏拖动区覆盖整条 bar
macx {
    HEADERS += \
        gui/macwindowchrome.h \
        streaming/video/macqteventpumpinputguard.h \
        streaming/video/overlayeventmonitor_mac.h
    SOURCES += \
        gui/macwindowchrome.mm \
        streaming/video/macqteventpumpinputguard.mm \
        streaming/video/overlayeventmonitor_mac.mm
}

linux:!config_SL {
    DEFINES += HAVE_LINUX_DISPLAY_EVENT_MONITOR
    HEADERS += streaming/video/overlayeventmonitor_linux.h
    SOURCES += streaming/video/overlayeventmonitor_linux.cpp
}

# Platform-specific renderers and decoders
ffmpeg {
    message(FFmpeg decoder selected)

    DEFINES += HAVE_FFMPEG
    SOURCES += \
        streaming/video/ffmpeg.cpp \
        streaming/video/av1obu.cpp \
        streaming/video/ffmpeg-renderers/genhwaccel.cpp \
        streaming/video/ffmpeg-renderers/sdlvid.cpp \
        streaming/video/ffmpeg-renderers/swframemapper.cpp \
        streaming/video/ffmpeg-renderers/pacer/pacer.cpp \
        streaming/video/ffmpeg-renderers/pacer/vrrpacingworker.cpp \
        streaming/video/ffmpeg-renderers/pacer/vrrpacingtrace.cpp \
        streaming/video/ffmpeg-renderers/pacer/vrr/profile.cpp \
        streaming/video/ffmpeg-renderers/pacer/vrr/vrrtargetwaiter.cpp \
        streaming/video/ffmpeg-renderers/pacer/vrr/vrrtimingcontroller.cpp \
        streaming/vrrratepolicy.cpp

    HEADERS += \
        streaming/video/ffmpeg.h \
        streaming/video/av1obu.h \
        streaming/video/ffmpeg-renderers/renderer.h \
        streaming/video/ffmpeg-renderers/genhwaccel.h \
        streaming/video/ffmpeg-renderers/sdlvid.h \
        streaming/video/ffmpeg-renderers/swframemapper.h \
        streaming/video/ffmpeg-renderers/pacer/pacer.h \
        streaming/video/ffmpeg-renderers/pacer/pacerstats.h \
        streaming/video/ffmpeg-renderers/pacer/presentstalldetector.h \
        streaming/video/framepacingpolicy.h \
        streaming/video/vrrpolicy.h

    # Nonary VRR pacer, ported from Nonary/moonlight-qt@c822745 (GPLv3)
    HEADERS += \
        settings/vrrtimingoptions.h \
        streaming/vrrratepolicy.h \
        streaming/video/timinggraph.h \
        streaming/video/videothreadpriority.h \
        streaming/video/ffmpeg-renderers/ivrrframepresenter.h \
        streaming/video/ffmpeg-renderers/vrrpreparedframe.h \
        streaming/video/ffmpeg-renderers/pacer/pacertelemetry.h \
        streaming/video/ffmpeg-renderers/pacer/vrrpacingworker.h \
        $$files(streaming/video/ffmpeg-renderers/pacer/vrr/*.h)
}
libva {
    message(VAAPI renderer selected)

    PKGCONFIG += libva
    DEFINES += HAVE_LIBVA
    SOURCES += streaming/video/ffmpeg-renderers/vaapi.cpp
    HEADERS += streaming/video/ffmpeg-renderers/vaapi.h
}
libva-x11 {
    message(VAAPI X11 support enabled)

    PKGCONFIG += libva-x11
    DEFINES += HAVE_LIBVA_X11
}
libva-wayland {
    message(VAAPI Wayland support enabled)

    PKGCONFIG += libva-wayland
    DEFINES += HAVE_LIBVA_WAYLAND
}
libva-drm {
    message(VAAPI DRM support enabled)

    PKGCONFIG += libva-drm
    DEFINES += HAVE_LIBVA_DRM
}
libvdpau {
    message(VDPAU renderer selected)

    DEFINES += HAVE_LIBVDPAU
    SOURCES += streaming/video/ffmpeg-renderers/vdpau.cpp
    HEADERS += streaming/video/ffmpeg-renderers/vdpau.h
}
mmal {
    message(MMAL renderer selected)

    DEFINES += HAVE_MMAL
    SOURCES += streaming/video/ffmpeg-renderers/mmal.cpp
    HEADERS += streaming/video/ffmpeg-renderers/mmal.h

    # We suppress EGL usage when MMAL is available because MMAL has
    # significantly better performance than EGL on the Pi. Setting
    # this option allows EGL usage even if built with MMAL support.
    #
    # It is highly recommended to also build with 'gpuslow' to avoid
    # EGL being preferred if direct DRM rendering is available.
    allow-egl-with-mmal {
        message(Allowing EGL usage with MMAL enabled)

        DEFINES += ALLOW_EGL_WITH_MMAL
    }
}
libdrm {
    message(DRM renderer selected)

    DEFINES += HAVE_DRM
    SOURCES += streaming/video/ffmpeg-renderers/drm.cpp
    HEADERS += streaming/video/ffmpeg-renderers/drm.h

    linux {
        !disable-masterhooks {
            message(Master hooks enabled)
            DEFINES += HAVE_DRM_MASTER_HOOKS
            SOURCES += masterhook.c masterhook_internal.c
            LIBS += -ldl -pthread
        }
    }
}
cuda {
    message(CUDA support enabled)

    DEFINES += HAVE_CUDA
    SOURCES += streaming/video/ffmpeg-renderers/cuda.cpp
    HEADERS += streaming/video/ffmpeg-renderers/cuda.h

    # ffnvcodec uses libdl in cuda_load_functions()/cuda_free_functions()
    LIBS += -ldl
}
libplacebo {
    message(Vulkan support enabled via libplacebo)

    DEFINES += HAVE_LIBPLACEBO_VULKAN
    SOURCES += \
        streaming/video/ffmpeg-renderers/plvk.cpp \
        streaming/video/ffmpeg-renderers/plvk_c.c
    HEADERS += \
        streaming/video/ffmpeg-renderers/plvk.h

    macx {
        SOURCES += streaming/video/ffmpeg-renderers/plvk_objc.mm
    }
}
config_EGL {
    message(EGL renderer selected)

    CONFIG += egl
    DEFINES += HAVE_EGL
    SOURCES += \
        streaming/video/ffmpeg-renderers/eglvid.cpp \
        streaming/video/ffmpeg-renderers/egl_extensions.cpp \
        streaming/video/ffmpeg-renderers/eglimagefactory.cpp
    HEADERS += \
        streaming/video/ffmpeg-renderers/eglvid.h \
        streaming/video/ffmpeg-renderers/eglimagefactory.h
}
config_SL {
    message(Steam Link build configuration selected)

    !disable-prebuilts {
        # Link against our NEON-optimized libopus build
        LIBS += -L$$PWD/../libs/steamlink/lib
        INCLUDEPATH += $$PWD/../libs/steamlink/include
        LIBS += -lopus -larmasm -lNE10
    }

    DEFINES += EMBEDDED_BUILD STEAM_LINK HAVE_SLVIDEO HAVE_SLAUDIO
    LIBS += -lSLVideo -lSLAudio

    SOURCES += \
        streaming/video/slvid.cpp \
        streaming/audio/renderers/slaud.cpp
    HEADERS += \
        streaming/video/slvid.h \
        streaming/audio/renderers/slaud.h
}
win32 {
    HEADERS += streaming/video/ffmpeg-renderers/dxutil.h
    LIBS += -liphlpapi
}
win32:!winrt {
    message(DXVA2 and D3D11VA renderers selected)

    SOURCES += \
        streaming/video/ffmpeg-renderers/dxva2.cpp \
        streaming/video/ffmpeg-renderers/d3d11va.cpp \
        streaming/video/ffmpeg-renderers/d3d11vrr.cpp \
        streaming/video/ffmpeg-renderers/amfsession.cpp \
        streaming/video/ffmpeg-renderers/pacer/dxvsyncsource.cpp

    HEADERS += \
        streaming/video/ffmpeg-renderers/dxva2.h \
        streaming/video/ffmpeg-renderers/d3d11va.h \
        streaming/video/ffmpeg-renderers/d3d11fencewait.h \
        streaming/video/ffmpeg-renderers/d3d11presentpolicy.h \
        streaming/video/ffmpeg-renderers/dxgipresent.h \
        streaming/video/ffmpeg-renderers/dxgiwaitable.h \
        windowsvblankvirtualization.h \
        streaming/video/ffmpeg-renderers/amfsession.h \
        streaming/video/ffmpeg-renderers/videotexturesampling.h \
        streaming/video/ffmpeg-renderers/pacer/dxvsyncsource.h
}
win32:!winrt {
    message(AMF enabled for AMD Drivers)

    SOURCES += \
        ../third-party/AMF/amf/public/common/AMFFactory.cpp \
        ../third-party/AMF/amf/public/common/AMFSTL.cpp \
        ../third-party/AMF/amf/public/common/Thread.cpp \
        ../third-party/AMF/amf/public/common/TraceAdapter.cpp \
        ../third-party/AMF/amf/public/common/Windows/ThreadWindows.cpp

    INCLUDEPATH += $$PWD/../third-party/AMF/amf
}
macx {
    message(VideoToolbox renderer selected)

    SOURCES += \
        streaming/video/ffmpeg-renderers/vt_base.mm \
        streaming/video/ffmpeg-renderers/vt_avsamplelayer.mm \
        streaming/video/ffmpeg-renderers/vt_metal.mm

    HEADERS += \
        streaming/video/ffmpeg-renderers/vt.h
}
discord-rpc {
    message(Discord integration enabled)

    LIBS += -ldiscord-rpc
    DEFINES += HAVE_DISCORD
}
embedded {
    message(Embedded build)

    DEFINES += EMBEDDED_BUILD
}
glslow {
    message(GL slow build)

    DEFINES += GL_IS_SLOW
}
vkslow {
    message(Vulkan slow build)

    DEFINES += VULKAN_IS_SLOW
}
gpuslow {
    message(GPU slow build)

    DEFINES += GL_IS_SLOW VULKAN_IS_SLOW
}
wayland {
    message(Wayland extensions enabled)

    DEFINES += HAS_WAYLAND
    SOURCES += streaming/video/ffmpeg-renderers/pacer/waylandvsyncsource.cpp
    HEADERS += streaming/video/ffmpeg-renderers/pacer/waylandvsyncsource.h
}

# Sharing a Qt-owned Wayland surface requires Qt's public Wayland native
# interface and SDL3's external-display properties. Older Qt and genuine SDL2
# builds retain the established SDL-owned window path.
wayland:linux:!android:!config_SL {
    versionAtLeast(QT_VERSION, 6.5.0) {
        # Qt 6.5/6.6 declare QWaylandApplication on Unix unconditionally;
        # QtGui's Wayland feature flag was introduced in Qt 6.7.
        QT_WAYLAND_NATIVE_INTERFACE = true
        versionAtLeast(QT_VERSION, 6.7.0) {
            !qtConfig(wayland): QT_WAYLAND_NATIVE_INTERFACE = false
        }
        equals(QT_WAYLAND_NATIVE_INTERFACE, true) {
            SDL2_PKG_VERSION = $$system(pkg-config --modversion sdl2 2>/dev/null)
            versionAtLeast(SDL2_PKG_VERSION, 2.32.50) {
                CONFIG += qt-sdl-wayland-bridge
            }
        }
    }
}

qt-sdl-wayland-bridge {
    message(Qt/SDL native Wayland bridge enabled)

    DEFINES += HAS_QT_SDL_WAYLAND_BRIDGE
    SOURCES += streaming/waylandqtsdlbridge.cpp streaming/waylandstreamwindow.cpp
    HEADERS += \
        streaming/waylandqtsdlbridge.h \
        streaming/waylandstreamwindow.h \
        streaming/waylandwindowmetrics.h
}

require-qt-sdl-wayland-bridge:!qt-sdl-wayland-bridge {
    error("The AppImage requires Linux, Qt 6.5+, Wayland, and sdl2-compat 2.32.50+")
}

RESOURCES += \
    resources.qrc \
    qml.qrc

TRANSLATIONS += \
    languages/qml_zh_CN.ts \
    languages/qml_de.ts \
    languages/qml_fr.ts \
    languages/qml_nb_NO.ts \
    languages/qml_ru.ts \
    languages/qml_es.ts \
    languages/qml_ja.ts \
    languages/qml_vi.ts \
    languages/qml_th.ts \
    languages/qml_ko.ts \
    languages/qml_hu.ts \
    languages/qml_nl.ts \
    languages/qml_sv.ts \
    languages/qml_tr.ts \
    languages/qml_uk.ts \
    languages/qml_zh_TW.ts \
    languages/qml_el.ts \
    languages/qml_hi.ts \
    languages/qml_it.ts \
    languages/qml_pt.ts \
    languages/qml_pt_BR.ts \
    languages/qml_pl.ts \
    languages/qml_cs.ts \
    languages/qml_he.ts \
    languages/qml_ckb.ts \
    languages/qml_lt.ts \
    languages/qml_et.ts \
    languages/qml_bg.ts \
    languages/qml_eo.ts \
    languages/qml_ta.ts

# Additional import path used to resolve QML modules in Qt Creator's code model
QML_IMPORT_PATH =

# Additional import path used to resolve QML modules just for Qt Quick Designer
QML_DESIGNER_IMPORT_PATH =

win32:CONFIG(release, debug|release): LIBS += -L$$OUT_PWD/../moonlight-common-c/release/ -lmoonlight-common-c
else:win32:CONFIG(debug, debug|release): LIBS += -L$$OUT_PWD/../moonlight-common-c/debug/ -lmoonlight-common-c
else:unix: LIBS += -L$$OUT_PWD/../moonlight-common-c/ -lmoonlight-common-c

INCLUDEPATH += $$PWD/../moonlight-common-c/moonlight-common-c/src
DEPENDPATH += $$PWD/../moonlight-common-c/moonlight-common-c/src

win32:CONFIG(release, debug|release): LIBS += -L$$OUT_PWD/../qmdnsengine/release/ -lqmdnsengine
else:win32:CONFIG(debug, debug|release): LIBS += -L$$OUT_PWD/../qmdnsengine/debug/ -lqmdnsengine
else:unix: LIBS += -L$$OUT_PWD/../qmdnsengine/ -lqmdnsengine

INCLUDEPATH += $$PWD/../qmdnsengine/qmdnsengine/src/include $$PWD/../qmdnsengine
DEPENDPATH += $$PWD/../qmdnsengine/qmdnsengine/src/include $$PWD/../qmdnsengine

win32:CONFIG(release, debug|release): LIBS += -L$$OUT_PWD/../h264bitstream/release/ -lh264bitstream
else:win32:CONFIG(debug, debug|release): LIBS += -L$$OUT_PWD/../h264bitstream/debug/ -lh264bitstream
else:unix: LIBS += -L$$OUT_PWD/../h264bitstream/ -lh264bitstream

INCLUDEPATH += $$PWD/../h264bitstream
DEPENDPATH += $$PWD/../h264bitstream

!winrt {
    win32:CONFIG(release, debug|release): LIBS += -L$$OUT_PWD/../AntiHooking/release/ -lAntiHooking
    else:win32:CONFIG(debug, debug|release): LIBS += -L$$OUT_PWD/../AntiHooking/debug/ -lAntiHooking

    INCLUDEPATH += $$PWD/../AntiHooking
    DEPENDPATH += $$PWD/../AntiHooking
}

unix:!macx: {
    isEmpty(PREFIX) {
        PREFIX = /usr/local
    }
    isEmpty(BINDIR) {
        BINDIR = bin
    }
    isEmpty(DATADIR) {
        DATADIR = share
    }

    target.path = $$PREFIX/$$BINDIR/

    desktop.files = deploy/linux/com.moonlight_stream.Moonlight.desktop
    desktop.path = $$PREFIX/$$DATADIR/applications/

    icons.files = res/moonlight.svg
    icons.path = $$PREFIX/$$DATADIR/icons/hicolor/scalable/apps/

    appstream.files = deploy/linux/com.moonlight_stream.Moonlight.appdata.xml
    appstream.path = $$PREFIX/$$DATADIR/metainfo/

    INSTALLS += target desktop icons appstream
}
win32 {
    RC_ICONS = moonlight.ico
    QMAKE_TARGET_COMPANY = Moonlight V+ Project
    QMAKE_TARGET_DESCRIPTION = Moonlight V+ for PC Game Streaming Client
    QMAKE_TARGET_PRODUCT = Moonlight V+ for PC
    QMAKE_TARGET_COMMENTS = VERSION_STR=$$MOONLIGHT_VERSION

    CONFIG -= embed_manifest_exe
    QMAKE_LFLAGS += /MANIFEST:embed /MANIFESTINPUT:$${PWD}/Moonlight.exe.manifest
}
macx {
    # Create Info.plist in object dir with the correct version string
    system(cp $$PWD/Info.plist $$OUT_PWD/Info.plist)
    system(sed -i -e 's/VERSION/$$MOONLIGHT_NUMERIC_VERSION/g' $$OUT_PWD/Info.plist)

    QMAKE_INFO_PLIST = $$OUT_PWD/Info.plist

    APP_BUNDLE_RESOURCES.files = moonlight.icns
    APP_BUNDLE_RESOURCES.path = Contents/Resources

    APP_BUNDLE_PLIST.files = $$OUT_PWD/Info.plist
    APP_BUNDLE_PLIST.path = Contents

    QMAKE_BUNDLE_DATA += APP_BUNDLE_RESOURCES APP_BUNDLE_PLIST

    !disable-prebuilts {
        APP_BUNDLE_FRAMEWORKS.files = $$files(../libs/mac/Frameworks/*.framework, true) $$files(../libs/mac/lib/*.dylib, true)
        APP_BUNDLE_FRAMEWORKS.path = Contents/Frameworks

        QMAKE_BUNDLE_DATA += APP_BUNDLE_FRAMEWORKS

        QMAKE_RPATHDIR += @executable_path/../Frameworks
    }
}

VERSION = "$$MOONLIGHT_NUMERIC_VERSION"
DEFINES += VERSION_STR=\\\"$$MOONLIGHT_VERSION\\\"
