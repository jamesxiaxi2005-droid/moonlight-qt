#include "session.h"
#include "../hangwatchdog.h"
#include "videocallbacks.h"
#include "clipboardhelperclient.h"
#include "filemappingclient.h"
#include "filemappingprotocoladapter.h"
#include "vfs/protocol_remote_vfs.h"
#include "filemappingux.h"
#include "settings/streamingpreferences.h"
#include "streaming/streamutils.h"
#include "streaming/transferqueue.h"
#include "streaming/transferwindow.h"
#ifdef HAS_QT_SDL_WAYLAND_BRIDGE
#include "streaming/waylandqtsdlbridge.h"
#include "streaming/waylandwindowmetrics.h"
#endif
#include "streaming/audio/dualsensehaptics.h"
#include "streaming/audio/dualsensehapticscalibration.h"
#ifdef MOONLIGHT_ENABLE_FUNCTION_TESTS
#include "streaming/input/stylusreplaytest.h"
#include "streaming/input/gamepadglyphs.h"
#endif
#include "streaming/video/overlaystatscontroller.h"
#include "video/taskbarprogress.h"
#include "settings/overlaymenusettings.h"
#include "backend/richpresencemanager.h"
#include "backend/nvhttp.h"
#include "streaming/hostcommandrunner.h"
#include "backend/identitymanager.h"
#include "backend/usbforwardingbackend.h"
#include "backend/usbforwardingenvironment.h"
#include "backend/usbforwardinglocalserver.h"
#include "gui/windowsdisplaygeometry.h"

#include <Limelight.h>
#include "SDL_compat.h"
#include "utils.h"
#include <QCoreApplication>
#include <QHostInfo>
#include <QThread>
#include <cmath>
#include <limits>

#ifdef HAVE_FFMPEG
#include "video/ffmpeg.h"
#endif
#include "video/framepacingpolicy.h"
#include "video/vrrpolicy.h"

#ifdef Q_OS_DARWIN
#include "streaming/video/macqteventpumpinputguard.h"
#endif

#ifdef HAVE_SLVIDEO
#include "video/slvid.h"
#endif

#include "video/pyrowave/pyrowavehoststore.h"
#include "video/pyrowave/pyrowaveruntime.h"
#include "video/pyrowave/pyrowavevideodecoder.h"

#ifdef Q_OS_WIN32
// Scaling the icon down on Win32 looks dreadful, so render at lower res
#define ICON_SIZE 32
#include <windows.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#else
#define ICON_SIZE 64
#endif

#define SDL_CODE_FLUSH_WINDOW_EVENT_BARRIER 100
#define SDL_CODE_GAMECONTROLLER_RUMBLE 101
#define SDL_CODE_GAMECONTROLLER_RUMBLE_TRIGGERS 102
#define SDL_CODE_GAMECONTROLLER_SET_MOTION_EVENT_STATE 103
#define SDL_CODE_GAMECONTROLLER_SET_CONTROLLER_LED 104
#define SDL_CODE_GAMECONTROLLER_SET_ADAPTIVE_TRIGGERS 105
#define SDL_CODE_FLUSH_TOUCHPAD_FRAME 106
#define SDL_CODE_CURSOR_UPDATE 107
#define SDL_CODE_FLUSH_CURSOR_VISIBILITY 108
// Restart the stream with the Stream Quality menu's pending choice
#define SDL_CODE_APPLY_STREAM_QUALITY 110
#if defined(Q_OS_WIN32) || defined(Q_OS_DARWIN) || \
        defined(HAVE_LINUX_DISPLAY_EVENT_MONITOR)
#define SDL_CODE_PROCESS_QT_OVERLAY_EVENTS 109
#endif
#define SDL_CODE_RESOLUTION_CHANGED 111
#define SDL_CODE_CONNECTION_INTERRUPTED 112
#define SDL_CODE_APPLY_STREAM_CONFIGURATION 113
#define SDL_CODE_LIVE_RESOLUTION_FIRST_FRAME 114

#include <openssl/rand.h>

#include <QtEndian>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QDir>
#include <QDateTime>
#include <QLocale>
#include <QFileInfo>
#include <QPointer>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QThreadPool>
#include <QRunnable>
#include <QReadLocker>
#include <QTimer>
#include <QSvgRenderer>
#include <QPainter>
#include <QImage>
#include <QGuiApplication>
#include <QCursor>
#include <QProcess>
#include <QScreen>
#include <QtGlobal>
#include <QMutexLocker>
#include <QUuid>
#include <QElapsedTimer>
#include <QUrl>

#include <utility>
#include <vector>

namespace {

// Drops queued events that only make sense for the connection that produced them
int SDLCALL keepConnectionIndependentEvent(void*, SDL_Event* event)
{
    return event->type != SDL_USEREVENT ||
           (event->user.code != SDL_CODE_GAMECONTROLLER_RUMBLE &&
            event->user.code != SDL_CODE_GAMECONTROLLER_RUMBLE_TRIGGERS &&
            event->user.code != SDL_CODE_RESOLUTION_CHANGED &&
            event->user.code != SDL_CODE_LIVE_RESOLUTION_FIRST_FRAME);
}

void stopControllerRumbleAtConnectionBoundary(SdlInputHandler* inputHandler)
{
    SDL_FilterEvents(keepConnectionIndependentEvent, nullptr);
    if (inputHandler != nullptr) {
        inputHandler->stopAllRumble();
    }
}

QRect qtWindowCreationGeometryForSdl(QWindow* window)
{
    if (!window) {
        return {};
    }

#ifdef Q_OS_WIN32
    const QRect nativeFrame = WindowsDisplayGeometry::windowRect(window);
    QRect nativeClient;
    if (WindowsDisplayGeometry::clientRectForOverlappedWindow(
                window, nativeFrame, nativeClient)) {
        return nativeClient;
    }
#endif

    const QRect client = window->geometry();
#ifdef Q_OS_DARWIN
    return client;
#else
#ifdef HAS_QT_SDL_WAYLAND_BRIDGE
    if (WaylandQtSdlBridge::isNativeWayland()) {
        return client;
    }
#endif
    const qreal scale = window->devicePixelRatio();
    return QRect(qRound(client.x() * scale),
                 qRound(client.y() * scale),
                 qMax(1, qRound(client.width() * scale)),
                 qMax(1, qRound(client.height() * scale)));
#endif
}

enum class SdlDisplayMatchPolicy
{
    AllowFallback,
    ExactOnly,
};

QScreen* qtScreenForSdlDisplay(int displayIndex,
                               SdlDisplayMatchPolicy matchPolicy = SdlDisplayMatchPolicy::AllowFallback)
{
    if (displayIndex < 0) {
        return nullptr;
    }

    const char* displayName = SDL_GetDisplayName(displayIndex);
    const QString name = displayName ? QString::fromUtf8(displayName) : QString();

#ifdef Q_OS_WIN32
    WindowsDisplayGeometry::Monitor monitor;
    if (WindowsDisplayGeometry::monitorForName(name, monitor)) {
        if (QScreen* screen = WindowsDisplayGeometry::screenForMonitor(monitor)) {
            return screen;
        }
    }
#endif

    const auto screens = QGuiApplication::screens();
    for (QScreen* screen : screens) {
        if (screen && screen->name().compare(name, Qt::CaseInsensitive) == 0) {
            return screen;
        }
    }

    SDL_Rect displayBounds;
    if (SDL_GetDisplayBounds(displayIndex, &displayBounds) == 0) {
        const QRect sdlBounds(displayBounds.x, displayBounds.y,
                              displayBounds.w, displayBounds.h);
        QList<QScreen*> sizeMatches;
        for (QScreen* screen : screens) {
            if (!screen) {
                continue;
            }
            if (screen->geometry() == sdlBounds) {
                return screen;
            }

            const qreal scale = screen->devicePixelRatio();
            const QSize nativeSize(qRound(screen->geometry().width() * scale),
                                   qRound(screen->geometry().height() * scale));
            if (nativeSize == sdlBounds.size()) {
                sizeMatches.append(screen);
            }
        }

        if (sizeMatches.size() == 1) {
            return sizeMatches.first();
        }
        if (matchPolicy == SdlDisplayMatchPolicy::AllowFallback) {
            if (QScreen* cursorScreen = QGuiApplication::screenAt(QCursor::pos())) {
                if (sizeMatches.contains(cursorScreen)) {
                    return cursorScreen;
                }
            }
        }
    }

    if (matchPolicy == SdlDisplayMatchPolicy::ExactOnly) {
        return nullptr;
    }

    if (QScreen* cursorScreen = QGuiApplication::screenAt(QCursor::pos())) {
        return cursorScreen;
    }
    return QGuiApplication::primaryScreen();
}

QRect qtOverlayGeometryForSdlWindow(SDL_Window* window)
{
    if (!window) {
        return {};
    }

    int x, y, width, height;
    SDL_GetWindowPosition(window, &x, &y);
    SDL_GetWindowSize(window, &width, &height);
    if (width <= 0 || height <= 0) {
        return {};
    }

    const int displayIndex = SDL_GetWindowDisplayIndex(window);

#ifdef Q_OS_DARWIN
    return QRect(x, y, width, height);
#else
#ifdef Q_OS_WIN32
    WindowsDisplayGeometry::Monitor monitor;
    if (WindowsDisplayGeometry::monitorForRect(
                QRect(x, y, width, height), monitor)) {
        QScreen* screen = WindowsDisplayGeometry::screenForMonitor(monitor);
        if (screen) {
            const qreal scale = WindowsDisplayGeometry::scaleFactor(monitor, screen);
            const QPoint logicalOrigin = screen->geometry().topLeft();
            return QRect(logicalOrigin.x() + qRound((x - monitor.bounds.left()) / scale),
                         logicalOrigin.y() + qRound((y - monitor.bounds.top()) / scale),
                         qMax(1, qRound(width / scale)),
                         qMax(1, qRound(height / scale)));
        }
    }
#endif

    QScreen* screen = qtScreenForSdlDisplay(displayIndex);
    SDL_Rect displayBounds;
    if (screen && displayIndex >= 0 &&
            SDL_GetDisplayBounds(displayIndex, &displayBounds) == 0) {
        const qreal scale = screen->devicePixelRatio();
        const QPoint logicalOrigin = screen->geometry().topLeft();
        return QRect(logicalOrigin.x() + qRound((x - displayBounds.x) / scale),
                     logicalOrigin.y() + qRound((y - displayBounds.y) / scale),
                     qMax(1, qRound(width / scale)),
                     qMax(1, qRound(height / scale)));
    }

    // Keep the overlay available if platform display metadata is incomplete.
    // At this point screen is the cursor screen or the primary screen.
    if (screen) {
        const qreal scale = screen->devicePixelRatio();
        const QSize logicalSize(qMax(1, qRound(width / scale)),
                                qMax(1, qRound(height / scale)));
        return QRect(screen->geometry().topLeft(), logicalSize);
    }

    return QRect(x, y, width, height);
#endif
}

// SDL 事件队列默认容量不小,但满的时候 SDL_PushEvent 会静默失败。这里排队
// 的事件丢了症状都很隐蔽(震动失灵、传感器停发、重连后画面不恢复等),
// 所以至少把失败写进日志。
static bool pushEventOrWarn(SDL_Event& event)
{
    const int result = SDL_PushEvent(&event);
    if (result <= 0) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Failed to queue SDL event (type=0x%x): %s",
                    event.type, result < 0 ? SDL_GetError() : "event was filtered");
        return false;
    }
    return true;
}

// 退出组合键的 glyph 文案,按键名按手柄 UI 风格显示
// (与 StreamSegue.qml 的 quitComboHintText 保持同一映射)
static QString gamepadQuitComboGlyphText(GamepadUiStyle style,
                                         StreamingPreferences::GamepadQuitCombo combo,
                                         bool swapFaceButtons)
{
    QString lb = gamepadLeftShoulderName(style);
    QString rb = gamepadRightShoulderName(style);
    // swapFaceButtons 在组合键匹配前交换事件,提示必须显示"要按的那颗物理
    // 键":逻辑面键取对侧位置(0↔1、2↔3)
    auto face = [style, swapFaceButtons](int logicalButton) {
        return gamepadFaceButtonGlyph(style, swapFaceButtons ? (logicalButton ^ 1) : logicalButton);
    };

    switch (combo) {
    case StreamingPreferences::GQC_SELECT_L1_R1_Y:
        return gamepadSelectButtonName(style) + "+" + lb + "+" + rb + "+" + face(3);
    case StreamingPreferences::GQC_START_L1_R1_A:
        return gamepadStartButtonName(style) + "+" + lb + "+" + rb + "+" + face(0);
    case StreamingPreferences::GQC_START_L1_R1_B:
        return gamepadStartButtonName(style) + "+" + lb + "+" + rb + "+" + face(1);
    case StreamingPreferences::GQC_L1_R1_X_Y:
        return lb + "+" + rb + "+" + face(2) + "+" + face(3);
    case StreamingPreferences::GQC_L1_R1_A_B:
        return lb + "+" + rb + "+" + face(0) + "+" + face(1);
    case StreamingPreferences::GQC_DEFAULT:
    default:
        return gamepadStartButtonName(style) + "+" + gamepadSelectButtonName(style) + "+" + lb +
               "+" + rb;
    }
}

// Qt key for an SDL key that navigates the overlay menu, or 0. Escape is
// handled separately (back/close on key-up).
static int overlayMenuNavigationKey(const SDL_KeyboardEvent& key)
{
    switch (key.keysym.sym) {
    case SDLK_UP:
        return Qt::Key_Up;
    case SDLK_DOWN:
        return Qt::Key_Down;
    case SDLK_LEFT:
        return Qt::Key_Left;
    case SDLK_RIGHT:
        return Qt::Key_Right;
    case SDLK_TAB:
        return (key.keysym.mod & KMOD_SHIFT) ? Qt::Key_Backtab : Qt::Key_Tab;
    case SDLK_PAGEUP:
        return Qt::Key_PageUp;
    case SDLK_PAGEDOWN:
        return Qt::Key_PageDown;
    case SDLK_RETURN:
    case SDLK_KP_ENTER:
        return Qt::Key_Return;
    case SDLK_SPACE:
        return Qt::Key_Space;
    case SDLK_BACKSPACE:
        return Qt::Key_Backspace;
    default:
        return 0;
    }
}

OverlayMenuPanel::MenuAction menuPlacementActionForPreference(
        StreamingPreferences::OverlayMenuPosition position)
{
    switch (position) {
    case StreamingPreferences::OMP_TOP_EDGE:
        return OverlayMenuPanel::MenuAction::SetMenuPlacementTop;
    case StreamingPreferences::OMP_RIGHT_EDGE:
        return OverlayMenuPanel::MenuAction::SetMenuPlacementRight;
    case StreamingPreferences::OMP_LEFT_EDGE:
        return OverlayMenuPanel::MenuAction::SetMenuPlacementLeft;
    case StreamingPreferences::OMP_BUTTON:
        return OverlayMenuPanel::MenuAction::SetMenuPlacementButton;
    case StreamingPreferences::OMP_DISABLED:
    default:
        return OverlayMenuPanel::MenuAction::SetMenuPlacementDisabled;
    }
}

std::optional<StreamingPreferences::OverlayMenuPosition> menuPlacementForAction(
        OverlayMenuPanel::MenuAction action)
{
    switch (action) {
    case OverlayMenuPanel::MenuAction::SetMenuPlacementTop:
        return StreamingPreferences::OMP_TOP_EDGE;
    case OverlayMenuPanel::MenuAction::SetMenuPlacementRight:
        return StreamingPreferences::OMP_RIGHT_EDGE;
    case OverlayMenuPanel::MenuAction::SetMenuPlacementLeft:
        return StreamingPreferences::OMP_LEFT_EDGE;
    case OverlayMenuPanel::MenuAction::SetMenuPlacementButton:
        return StreamingPreferences::OMP_BUTTON;
    case OverlayMenuPanel::MenuAction::SetMenuPlacementDisabled:
        return StreamingPreferences::OMP_DISABLED;
    default:
        return std::nullopt;
    }
}

#ifdef Q_OS_WIN32
bool qtWindowNativeMonitorBounds(QWindow* window, QRect& bounds)
{
    WindowsDisplayGeometry::Monitor monitor;
    if (!WindowsDisplayGeometry::monitorForWindow(window, monitor)) {
        return false;
    }

    bounds = monitor.bounds;
    return bounds.isValid();
}
#endif
}

#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
#include <QQuickOpenGLUtils>
#endif

#define CONN_TEST_SERVER "qt.conntest.moonlight-stream.org"

CONNECTION_LISTENER_CALLBACKS Session::k_ConnCallbacks = {
    Session::clStageStarting,
    nullptr,
    Session::clStageFailed,
    nullptr,
    Session::clConnectionTerminated,
    Session::clLogMessage,
    Session::clRumble,
    Session::clConnectionStatusUpdate,
    Session::clSetHdrMode,
    Session::clRumbleTriggers,
    Session::clSetMotionEventState,
    Session::clSetControllerLED,
    Session::clSetAdaptiveTriggers,
    Session::clResolutionChanged,
    Session::clClipboardData,
    Session::clCursorUpdate,
    nullptr,
    nullptr,
};

Session* Session::s_ActiveSession;
QSemaphore Session::s_ActiveSessionSemaphore(1);

QString abrHttpErrorDetail(const GfeHttpResponseException& error)
{
    const auto& object = error.getErrorObject();
    QString message = object.value("error").toString();
    if (message.isEmpty()) {
        message = object.value("message").toString();
    }
    if (message.isEmpty() && error.getStatusCode() < 300) {
        message = QString::fromUtf8(error.getStatusMessage());
    }
    const QString code = object.value("error_code").toString();
    if (!code.isEmpty()) {
        message = code + (message.isEmpty() ? QString() : QStringLiteral(": ") + message);
    }
    return message.isEmpty() ? QStringLiteral("HTTP %1").arg(error.getStatusCode())
                             : QStringLiteral("HTTP %1: %2")
                                   .arg(error.getStatusCode())
                                   .arg(message.simplified().left(512));
}

QString abrNetworkErrorDetail(const QtNetworkReplyException& error)
{
    if (error.getError() == QNetworkReply::SslHandshakeFailedError) {
        return QStringLiteral("tls_certificate_error");
    }
    if (error.getError() == QNetworkReply::TimeoutError) {
        return QStringLiteral("request_timeout");
    }
    return QStringLiteral("network_error_%1").arg(static_cast<int>(error.getError()));
}

bool waitForAbrRetry(const std::shared_ptr<std::atomic_bool>& cancelled, int delayMs)
{
    if (cancelled->load()) {
        return false;
    }
    QEventLoop loop;
    QTimer cancellationTimer;
    QObject::connect(&cancellationTimer, &QTimer::timeout, &loop, [&] {
        if (cancelled->load()) {
            loop.quit();
        }
    });
    cancellationTimer.start(25);
    QTimer::singleShot(delayMs, Qt::PreciseTimer, &loop, &QEventLoop::quit);
    loop.exec(QEventLoop::ExcludeUserInputEvents);
    return !cancelled->load();
}

class AbrConfigureTask : public QRunnable
{
public:
    AbrConfigureTask(NvAddress address, uint16_t httpsPort, QSslCertificate serverCert,
                     QString uuid, std::shared_ptr<SunshineAbrRuntime> runtime,
                     SunshineAbrRuntime::Job job, int maxBitrateKbps = 0)
        : m_Address(address), m_HttpsPort(httpsPort), m_ServerCert(serverCert), m_Uuid(uuid),
          m_Runtime(std::move(runtime)), m_Job(std::move(job)),
          m_MaxBitrateKbps(maxBitrateKbps > 0 ? maxBitrateKbps : m_Job.bitrateKbps)
    {
    }

    void run() override
    {
        try {
            QElapsedTimer deadline;
            deadline.start();
            NvHTTP http(m_Address, m_HttpsPort, m_ServerCert, true, nullptr, m_Uuid);
            http.setRequestCancellation(m_Job.cancelled);
            QJsonObject capabilities;
            const int capabilityTimeoutMs = qMin(2000, int(6000 - deadline.elapsed()));
            if (capabilityTimeoutMs <= 0) {
                throw QtNetworkReplyException(QNetworkReply::TimeoutError,
                                              "ABR configure deadline expired");
            }
            if (!http.getAbrCapabilities(nullptr, &capabilities, capabilityTimeoutMs)) {
                m_Runtime->finish(m_Job, SunshineAbrRuntime::State::Unsupported);
                return;
            }
            const bool bindingFeature = capabilities.value("features")
                                            .toArray()
                                            .contains(QStringLiteral("session_binding"));
            const bool sessionBinding =
                capabilities.value("version").toInt() >= 2 && bindingFeature;
            if (capabilities.value("version").toInt() >= 2 && !bindingFeature) {
                qWarning() << "Sunshine ABR v2 host did not advertise session binding";
                m_Runtime->finish(m_Job, SunshineAbrRuntime::State::Degraded,
                                  QStringLiteral("invalid_abr_capabilities"));
                return;
            }
            QJsonObject response;
            std::optional<GfeHttpResponseException> lastTransientError;
            constexpr int delays[] = { 200, 400, 800, 1000 };
            for (int attempt = 0; attempt < 5; ++attempt) {
                if (m_Job.cancelled->load()) {
                    return;
                }
                const int remainingMs = int(6000 - deadline.elapsed());
                if (remainingMs <= 0) {
                    if (lastTransientError) {
                        throw *lastTransientError;
                    }
                    throw QtNetworkReplyException(QNetworkReply::TimeoutError,
                                                  "ABR configure deadline expired");
                }
                try {
                    response = http.configureAbr(true, 0, m_MaxBitrateKbps, "balanced",
                                                 qMin(2000, remainingMs));
                    break;
                } catch (const GfeHttpResponseException& error) {
                    if (attempt == 4 ||
                        !SunshineAbrRuntime::retryableConfigure(
                            error.getStatusCode(), error.getErrorObject(), sessionBinding) ||
                        deadline.elapsed() + delays[attempt] >= 6000) {
                        throw;
                    }
                    qInfo() << "Sunshine ABR configure waiting:" << abrHttpErrorDetail(error);
                    lastTransientError = error;
                    m_Runtime->finish(m_Job, SunshineAbrRuntime::State::Enabling,
                                      abrHttpErrorDetail(error));
                    if (!waitForAbrRetry(m_Job.cancelled, delays[attempt])) {
                        return;
                    }
                }
            }
            const bool explicitFailure = response.value("success") == QJsonValue(false);
            if (explicitFailure ||
                (sessionBinding && response.value("success") != QJsonValue(true))) {
                QString detail = response.value("error_code").toString().left(96);
                if (detail.isEmpty()) {
                    detail = QStringLiteral("abr_config_rejected");
                }
                qWarning() << "Sunshine ABR configure rejected:" << detail;
                m_Runtime->finish(m_Job, SunshineAbrRuntime::State::HostRejected, detail);
                return;
            }
            const QString sessionToken = response.value("sessionToken").toString();
            if (sessionBinding &&
                (sessionToken.isEmpty() || response.value("enabled") != QJsonValue(true) ||
                 response.value("initialBitrate").toInt(0) <= 0)) {
                qWarning() << "Sunshine ABR configure returned an invalid session binding";
                m_Runtime->finish(m_Job, SunshineAbrRuntime::State::Degraded,
                                  QStringLiteral("invalid_abr_session_binding"));
                return;
            }
            const int initialBitrate = response.value("initialBitrate").toInt(m_Job.bitrateKbps);
            const QString reason =
                response.value("bitrateApplyError").toString().simplified().left(512);
            if (!reason.isEmpty() && m_Runtime->shouldLogApplyFailure()) {
                qWarning() << "Sunshine ABR initial bitrate request was not applied:" << reason;
            }
            m_Runtime->finish(m_Job, SunshineAbrRuntime::State::Active, reason, initialBitrate,
                              sessionToken, sessionBinding);
        } catch (const GfeHttpResponseException& error) {
            qWarning() << "Sunshine ABR configure failed:" << error.toQString();
            m_Runtime->finish(
                m_Job,
                SunshineAbrRuntime::httpFailureState(
                    error.getStatusCode(), error.getErrorObject().value("error_code").toString()),
                abrHttpErrorDetail(error));
        } catch (const QtNetworkReplyException& error) {
            if (!m_Job.cancelled->load()) {
                qWarning() << "Sunshine ABR configure failed:" << error.toQString();
                m_Runtime->finish(m_Job,
                                  error.getError() == QNetworkReply::SslHandshakeFailedError
                                      ? SunshineAbrRuntime::State::AuthenticationFailed
                                      : SunshineAbrRuntime::State::Degraded,
                                  abrNetworkErrorDetail(error));
            }
        } catch (const std::exception& error) {
            qWarning() << "Sunshine ABR configure failed:" << error.what();
            m_Runtime->finish(m_Job, SunshineAbrRuntime::State::Degraded,
                              QString::fromUtf8(error.what()));
        }
    }

private:
    NvAddress m_Address;
    uint16_t m_HttpsPort;
    QSslCertificate m_ServerCert;
    QString m_Uuid;
    std::shared_ptr<SunshineAbrRuntime> m_Runtime;
    SunshineAbrRuntime::Job m_Job;
    int m_MaxBitrateKbps;
};

class AbrDisableTask : public QRunnable
{
public:
    AbrDisableTask(NvAddress address, uint16_t httpsPort, QSslCertificate serverCert, QString uuid,
                   QString token)
        : m_Address(address), m_HttpsPort(httpsPort), m_ServerCert(serverCert), m_Uuid(uuid),
          m_Token(std::move(token))
    {
    }

    void run() override
    {
        if (m_Token.isEmpty()) {
            qWarning() << "Refusing Sunshine ABR disable without a session token";
            return;
        }
        try {
            NvHTTP http(m_Address, m_HttpsPort, m_ServerCert, true, nullptr, m_Uuid);
            const auto response = http.configureAbr(false, 0, 0, "balanced", 1000, m_Token);
            if (response.value("success") != QJsonValue(true) ||
                response.value("enabled") != QJsonValue(false) ||
                response.value("sessionToken") != m_Token) {
                qWarning() << "Sunshine ABR disable returned an invalid response:" << response;
            }
        } catch (const std::exception& error) {
            qWarning() << "Sunshine ABR bound disable failed:" << error.what();
        }
    }

private:
    NvAddress m_Address;
    uint16_t m_HttpsPort;
    QSslCertificate m_ServerCert;
    QString m_Uuid;
    QString m_Token;
};

class AbrFeedbackTask : public QRunnable
{
public:
    AbrFeedbackTask(NvAddress address, uint16_t httpsPort, QSslCertificate serverCert, QString uuid,
                    double packetLoss, double rttMs, double decodeFps, int droppedFrames,
                    std::shared_ptr<SunshineAbrRuntime> runtime, SunshineAbrRuntime::Job job)
        : m_Address(address), m_HttpsPort(httpsPort), m_ServerCert(serverCert), m_Uuid(uuid),
          m_PacketLoss(packetLoss), m_RttMs(rttMs), m_DecodeFps(decodeFps),
          m_DroppedFrames(droppedFrames), m_Runtime(std::move(runtime)), m_Job(std::move(job))
    {
    }

    virtual void run() override
    {
        if (m_Job.sessionBinding && m_Job.sessionToken.isEmpty()) {
            qWarning() << "Refusing Sunshine ABR feedback without a session token";
            m_Runtime->finish(m_Job, SunshineAbrRuntime::State::Degraded,
                              QStringLiteral("Missing ABR session token"));
            return;
        }
        try {
            NvHTTP http(m_Address, m_HttpsPort, m_ServerCert, true, nullptr, m_Uuid);
            http.setRequestCancellation(m_Job.cancelled);
            QJsonObject response =
                http.sendAbrFeedback(m_PacketLoss, m_RttMs, m_DecodeFps, m_DroppedFrames,
                                     m_Job.bitrateKbps, 2000, m_Job.sessionToken);

            const bool explicitFailure = response.value("success") == QJsonValue(false);
            int newBitrate = 0;
            const QJsonValue newBitrateValue = response.value("newBitrate");
            if (newBitrateValue.isDouble()) {
                const double value = newBitrateValue.toDouble();
                if (std::isfinite(value) && value > 0 &&
                    value <= (std::numeric_limits<int>::max)() && std::floor(value) == value) {
                    newBitrate = static_cast<int>(value);
                }
            }
            const bool accepted =
                !explicitFailure &&
                (!m_Job.sessionBinding || (response.value("success") == QJsonValue(true) &&
                                           response.value("sessionToken") == m_Job.sessionToken &&
                                           response.value("bitrateRequested").isBool()));
            const bool invalidBitrateShape =
                (response.contains("newBitrate") && newBitrate <= 0) ||
                (m_Job.sessionBinding && (response.value("bitrateRequested") == QJsonValue(true)
                                              ? newBitrate <= 0
                                              : response.contains("newBitrate")));
            if (!accepted || invalidBitrateShape) {
                QString detail = response.value("error_code").toString().left(96);
                if (detail.isEmpty()) {
                    detail = QStringLiteral("invalid_abr_feedback_response");
                }
                qWarning() << "Sunshine ABR feedback rejected:" << detail;
                m_Runtime->finish(m_Job, SunshineAbrRuntime::State::Degraded, detail);
            } else {
                QString detail;
                if (response.value("bitrateApplied") == QJsonValue(false)) {
                    detail = response.value("bitrateApplyError").toString().left(512);
                    if (detail.isEmpty()) {
                        detail = response.value("reason").toString().left(512);
                    }
                    if (!detail.isEmpty() && m_Runtime->shouldLogApplyFailure()) {
                        qWarning() << "Sunshine ABR bitrate request was not applied:" << detail;
                    }
                }
                m_Runtime->finish(m_Job, SunshineAbrRuntime::State::Active, detail, newBitrate);
            }
        } catch (const GfeHttpResponseException& e) {
            qWarning() << "Sunshine ABR feedback failed:" << e.toQString();
            const QJsonObject error = e.getErrorObject();
            const bool explicitTerminalVerdict = error.value("success") == QJsonValue(false) &&
                                                 error.value("error_code").isString() &&
                                                 !error.value("error_code").toString().isEmpty() &&
                                                 error.value("retryable") == QJsonValue(false);
            const bool transientServerError =
                e.getStatusCode() >= 500 &&
                (!explicitTerminalVerdict || error.value("retryable") == QJsonValue(true));
            m_Runtime->finish(m_Job,
                              SunshineAbrRuntime::httpFailureState(
                                  e.getStatusCode(), error.value("error_code").toString()),
                              abrHttpErrorDetail(e), 0, {}, false, transientServerError);
        } catch (const QtNetworkReplyException& e) {
            if (!m_Job.cancelled->load()) {
                qWarning() << "Sunshine ABR feedback failed:" << e.toQString();
                m_Runtime->finish(m_Job,
                                  e.getError() == QNetworkReply::SslHandshakeFailedError
                                      ? SunshineAbrRuntime::State::AuthenticationFailed
                                      : SunshineAbrRuntime::State::Degraded,
                                  abrNetworkErrorDetail(e), 0, {}, false,
                                  e.getError() != QNetworkReply::SslHandshakeFailedError &&
                                      e.getError() != QNetworkReply::OperationCanceledError);
            }
        } catch (const std::exception& e) {
            qWarning() << "Sunshine ABR feedback failed:" << e.what();
            m_Runtime->finish(m_Job, SunshineAbrRuntime::State::Degraded,
                              QString::fromUtf8(e.what()));
        }
    }

private:
    NvAddress m_Address;
    uint16_t m_HttpsPort;
    QSslCertificate m_ServerCert;
    QString m_Uuid;
    double m_PacketLoss;
    double m_RttMs;
    double m_DecodeFps;
    int m_DroppedFrames;
    std::shared_ptr<SunshineAbrRuntime> m_Runtime;
    SunshineAbrRuntime::Job m_Job;
};

QString fileMappingStateName(OverlayMenuPanel::FileMappingState state)
{
    return FileMappingUx::stateName(state);
}

QString appendFileMappingDiagnostic(const QString& event,
                                    const QString& detail = QString(),
                                    const QString& hostUuid = QString(),
                                    const QString& sessionId = QString())
{
    return FileMappingUx::appendDiagnostic(event, detail, hostUuid, sessionId);
}

bool isFileMappingPathInsideDirectory(const QString& path, const QString& directory)
{
    const QString target = QDir::cleanPath(QFileInfo(path).canonicalFilePath());
    const QString base = QDir::cleanPath(QFileInfo(directory).canonicalFilePath());
    if (target.isEmpty() || base.isEmpty()) {
        return false;
    }

#if defined(Q_OS_WIN)
    return target.compare(base, Qt::CaseInsensitive) == 0 ||
           target.startsWith(base + QLatin1Char('/'), Qt::CaseInsensitive);
#else
    return target == base || target.startsWith(base + QLatin1Char('/'));
#endif
}

bool isMoonlightGeneratedFileMappingMirrorPath(const QString& path)
{
    if (path.isEmpty() || QFileInfo(path).fileName() == QStringLiteral("Latest")) {
        return false;
    }
    return isFileMappingPathInsideDirectory(path, FileMappingUx::diagnosticsDirectory());
}

class FileMappingSmokeTask : public QRunnable
{
public:
    FileMappingSmokeTask(NvComputer computer,
                         QString mappingId,
                         QString path,
                         quint64 offset,
                         quint32 length,
                         int timeoutMs)
        : m_Computer(std::move(computer)),
          m_MappingId(std::move(mappingId)),
          m_Path(std::move(path)),
          m_Offset(offset),
          m_Length(length),
          m_TimeoutMs(timeoutMs)
    {
    }

    virtual void run() override
    {
        FileMappingClient client(&m_Computer);
        FileMappingClient::SmokeResult result = client.smokeRead(m_MappingId,
                                                                 m_Path,
                                                                 m_Offset,
                                                                 m_Length,
                                                                 m_TimeoutMs);
        if (!result.ok) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "File mapping smoke failed: mapping=%s path=%s error=%s",
                        m_MappingId.toUtf8().constData(),
                        m_Path.toUtf8().constData(),
                        result.error.toUtf8().constData());
            return;
        }

        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "File mapping smoke passed: mapping=%s path=%s",
                    m_MappingId.toUtf8().constData(),
                    m_Path.toUtf8().constData());
    }

private:
    NvComputer m_Computer;
    QString m_MappingId;
    QString m_Path;
    quint64 m_Offset;
    quint32 m_Length;
    int m_TimeoutMs;
};

int readBoundedEnvInt(const char* name, int fallback, int minimum, int maximum)
{
    bool ok = false;
    int value = qEnvironmentVariableIntValue(name, &ok);
    if (!ok) {
        return fallback;
    }
    return qBound(minimum, value, maximum);
}

void Session::clStageStarting(int stage)
{
    // We know this is called on the same thread as LiStartConnection()
    // which happens to be the main thread, so it's cool to interact
    // with the GUI in these callbacks.
    emit s_ActiveSession->stageStarting(QString::fromLocal8Bit(LiGetStageName(stage)));
}

void Session::clStageFailed(int stage, int errorCode)
{
    if (s_ActiveSession->m_SuppressConnectionErrorDialog ||
        s_ActiveSession->m_RecoveryBudget.active() || s_ActiveSession->m_ConnectionCancel) {
        return;
    }
    // Perform the port test now, while we're on the async connection thread and not blocking the UI.
    unsigned int portFlags = LiGetPortFlagsFromStage(stage);
    s_ActiveSession->m_PortTestResults = LiTestClientConnectivity(CONN_TEST_SERVER, 443, portFlags);

    char failingPorts[128];
    LiStringifyPortFlags(portFlags, ", ", failingPorts, sizeof(failingPorts));

    // Suppress the failure popup while we're silently retrying a reconnect
    if (s_ActiveSession->m_SuppressConnectionErrorDialog) {
        return;
    }

    emit s_ActiveSession->stageFailed(QString::fromLocal8Bit(LiGetStageName(stage)), errorCode, QString(failingPorts));
}

void Session::clConnectionTerminated(int errorCode)
{
    if (s_ActiveSession->m_ShouldExit || s_ActiveSession->m_ConnectionCancel) {
        return;
    }
    // Decide whether this looks like a transient network interruption that we
    // should try to silently reconnect from, rather than tearing down the
    // session and dropping the user back to the app grid.
    bool recoverable;
    switch (errorCode) {
    case ML_ERROR_HOST_RESTART:
        recoverable = s_ActiveSession->m_RestartRecoveryEligible;
        break;
    case ML_ERROR_GRACEFUL_TERMINATION:
    case ML_ERROR_PROTECTED_CONTENT:
    case ML_ERROR_FRAME_CONVERSION:
        // Graceful quit or host-side fatal errors: don't try to reconnect.
        recoverable = false;
        break;
    default:
        // NO_VIDEO_TRAFFIC / NO_VIDEO_FRAME / UNEXPECTED_EARLY_TERMINATION and
        // unknown codes are treated as recoverable network problems.
        recoverable = true;
        break;
    }

    // Only attempt reconnect if video actually started and the user didn't request
    // to quit. A window alone is not enough here: startup failures can create the
    // SDL window, then terminate before the first frame and otherwise loop forever
    // behind a black screen.
    if (recoverable &&
        (s_ActiveSession->m_HasReceivedVideo ||
         (errorCode == ML_ERROR_HOST_RESTART && s_ActiveSession->m_RestartRecoveryEligible)) &&
        !s_ActiveSession->m_ShouldExit && !s_ActiveSession->m_ConnectionCancel) {

        s_ActiveSession->m_LastTerminationErrorCode = errorCode;
        if (errorCode == ML_ERROR_HOST_RESTART) {
            s_ActiveSession->m_ExplicitRestartRecovery = true;
        }
        s_ActiveSession->m_RecoveryBudget.disarmFrames();
        s_ActiveSession->m_RecoveryFrameReceived = false;
        s_ActiveSession->m_RecoveryBudget.begin(RecoveryBudget::nowMs());
        const bool alreadyInterrupted = s_ActiveSession->m_ConnectionInterrupted.exchange(true);
        if (alreadyInterrupted || s_ActiveSession->m_ReconnectInProgress) {
            return;
        }

        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Connection interrupted (error %d); attempting to reconnect",
                    errorCode);

        // Wake the main loop so it can begin the reconnect flow
        SDL_Event event = {};
        event.type = SDL_USEREVENT;
        event.user.code = SDL_CODE_CONNECTION_INTERRUPTED;
        pushEventOrWarn(event);
        return;
    }

    // A delivered stop wins even while a previous restart is being recovered.
    s_ActiveSession->m_ConnectionCancel = true;
    s_ActiveSession->m_ConnectionInterrupted = false;
    s_ActiveSession->m_LastTerminationErrorCode = errorCode;
    s_ActiveSession->m_RecoveryBudget.disarmFrames();
    if (s_ActiveSession->m_ReconnectInProgress) {
        return;
    }
    if (!s_ActiveSession->m_RecoveryBudget.active() && !s_ActiveSession->m_ShouldExit) {
        unsigned int portFlags = LiGetPortFlagsFromTerminationErrorCode(errorCode);
        s_ActiveSession->m_PortTestResults =
            LiTestClientConnectivity(CONN_TEST_SERVER, 443, portFlags);
    }
    // Display the termination dialog if this was not intended
    s_ActiveSession->displayTerminationError(errorCode);

    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "Connection terminated: %d",
                 errorCode);

    // Push a quit event to the main loop
    SDL_Event event;
    event.type = SDL_QUIT;
    event.quit.timestamp = SDL_GetTicks();
    pushEventOrWarn(event);
}

void Session::displayTerminationError(int errorCode)
{
    unsigned int portFlags = LiGetPortFlagsFromTerminationErrorCode(errorCode);

    switch (errorCode) {
    case ML_ERROR_GRACEFUL_TERMINATION:
        break;

    case ML_ERROR_HOST_RESTART:
        m_UnexpectedTermination = true;
        emit displayLaunchError(
            m_RestartRecoveryFailureText.isEmpty()
                ? tr("Couldn't recover the Desktop stream after the host restarted.")
                : m_RestartRecoveryFailureText);
        break;
    case ML_ERROR_NO_VIDEO_TRAFFIC:
        m_UnexpectedTermination = true;

        {
            char ports[128];
            SDL_assert(portFlags != 0);
            LiStringifyPortFlags(portFlags, ", ", ports, sizeof(ports));
            emit displayLaunchError(tr("No video received from host.") + "\n\n"+
                                    tr("Check your firewall and port forwarding rules for port(s): %1").arg(ports));
        }
        break;

    case ML_ERROR_NO_VIDEO_FRAME:
        m_UnexpectedTermination = true;
        emit displayLaunchError(tr("Your network connection isn't performing well. Reduce your video bitrate setting or try a faster connection."));
        break;

    case ML_ERROR_PROTECTED_CONTENT:
    case ML_ERROR_UNEXPECTED_EARLY_TERMINATION:
        m_UnexpectedTermination = true;
        emit displayLaunchError(tr("Something went wrong on your host PC when starting the stream.") + "\n\n" +
                                tr("Make sure you don't have any DRM-protected content open on your host PC. You can also try restarting your host PC."));
        break;

    case ML_ERROR_FRAME_CONVERSION:
        m_UnexpectedTermination = true;
        emit displayLaunchError(tr("The host PC reported a fatal video encoding error.") + "\n\n" +
                                tr("Try disabling HDR mode, changing the streaming resolution, or changing your host PC's display resolution."));
        break;

    default:
        m_UnexpectedTermination = true;

        // We'll assume large errors are hex values
        bool hexError = qAbs(errorCode) > 1000;
        emit displayLaunchError(tr("Connection terminated") + "\n\n" +
                                tr("Error code: %1").arg(errorCode, hexError ? 8 : 0, hexError ? 16 : 10, QChar('0')));
        break;
    }
}


void Session::clLogMessage(const char* format, ...)
{
    va_list ap;

    va_start(ap, format);
    SDL_LogMessageV(SDL_LOG_CATEGORY_APPLICATION,
                    SDL_LOG_PRIORITY_INFO,
                    format,
                    ap);
    va_end(ap);
}

bool Session::queueTouchpadFrameFlush()
{
    // Push an event onto the main loop so touchpad contacts already queued by
    // SDL can be collected into a single frame before they are sent.
    SDL_Event flushEvent = {};
    flushEvent.type = SDL_USEREVENT;
    flushEvent.user.code = SDL_CODE_FLUSH_TOUCHPAD_FRAME;
    return SDL_PushEvent(&flushEvent) > 0;
}

bool Session::queueCursorVisibilityFlush()
{
    // Called from SDL's timer thread. Cursor APIs must run on the main thread on
    // macOS, so bounce back through the event loop.
    SDL_Event flushEvent = {};
    flushEvent.type = SDL_USEREVENT;
    flushEvent.user.code = SDL_CODE_FLUSH_CURSOR_VISIBILITY;
    return SDL_PushEvent(&flushEvent) > 0;
}

void Session::clRumble(unsigned short controllerNumber, unsigned short lowFreqMotor, unsigned short highFreqMotor)
{
    // We push an event for the main thread to handle in order to properly synchronize
    // with the removal of game controllers that could result in our game controller
    // going away during this callback.
    SDL_Event rumbleEvent = {};
    rumbleEvent.type = SDL_USEREVENT;
    rumbleEvent.user.code = SDL_CODE_GAMECONTROLLER_RUMBLE;
    rumbleEvent.user.data1 = (void*)(uintptr_t)controllerNumber;
    rumbleEvent.user.data2 = (void*)(uintptr_t)((lowFreqMotor << 16) | highFreqMotor);
    pushEventOrWarn(rumbleEvent);
}

void Session::clConnectionStatusUpdate(int connectionStatus)
{
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Connection status update: %d",
                connectionStatus);

    if (!s_ActiveSession->m_Preferences->connectionWarnings) {
        return;
    }

    if (s_ActiveSession->m_MouseEmulationRefCount > 0) {
        // Don't display the overlay if mouse emulation is already using it
        return;
    }

    switch (connectionStatus)
    {
    case CONN_STATUS_POOR:
        s_ActiveSession->m_OverlayManager.updateOverlayText(Overlay::OverlayStatusUpdate,
                                                            s_ActiveSession->m_StreamConfig.bitrate > 5000 ?
                                                                "Slow connection to PC\nReduce your bitrate" : "Poor connection to PC");
        s_ActiveSession->m_OverlayManager.setOverlayState(Overlay::OverlayStatusUpdate, true);
        break;
    case CONN_STATUS_OKAY:
        s_ActiveSession->m_OverlayManager.setOverlayState(Overlay::OverlayStatusUpdate, false);
        break;
    }
}

void Session::clSetHdrMode(bool enabled, void* hdrMetadata)
{
    // Renderers retrieve this same snapshot through LiGetHdrMetadata(). Keep
    // accepting the callback argument so our listener ABI matches common-c.
    Q_UNUSED(hdrMetadata);

    // If we're in the process of recreating our decoder when we get
    // this callback, we'll drop it. The main thread will make the
    // callback when it finishes creating the new decoder.
    if (SDL_TryLockMutex(s_ActiveSession->m_DecoderLock) == 0) {
        IVideoDecoder* decoder = s_ActiveSession->m_VideoDecoder;
        if (decoder != nullptr) {
            decoder->setHdrMode(enabled);
        }
        SDL_UnlockMutex(s_ActiveSession->m_DecoderLock);
    }
}

void Session::clClipboardData(const char* data, int length)
{
    Session* session = s_ActiveSession;
    if (session == nullptr) {
        return;
    }

    std::lock_guard<std::mutex> lock(session->m_ClipboardHelperMutex);
    if (session->m_ClipboardHelper == nullptr) {
        return;
    }

    // Queues internally; safe to call from the recv thread.
    session->m_ClipboardHelper->handleIncomingFrame(data, length);
}

void Session::stopClipboardHelper()
{
    ClipboardHelperClient* helper;
    {
        // Detach only after any in-flight receive callback has returned.
        // Do not hold the lock while waiting for the helper process to exit.
        std::lock_guard<std::mutex> lock(m_ClipboardHelperMutex);
        helper = m_ClipboardHelper;
        m_ClipboardHelper = nullptr;
    }
    delete helper;
}

void Session::clCursorUpdate(const LI_CURSOR_UPDATE* update)
{
    Session* session = s_ActiveSession;
    if (session == nullptr || update == nullptr) {
        return;
    }

    auto pending = std::make_shared<RemoteCursorUpdate>();
    pending->hasShape = (update->flags & LI_CURSOR_UPDATE_FLAG_SHAPE) != 0;
    pending->visible = (update->flags & LI_CURSOR_UPDATE_FLAG_VISIBLE) != 0;
    pending->shapeId = update->shapeId;
    pending->width = update->width;
    pending->height = update->height;
    pending->hotspotX = update->hotspotX;
    pending->hotspotY = update->hotspotY;
    if (pending->hasShape && update->pixels != nullptr && update->pixelDataLength != 0) {
        pending->bgra = QByteArray(
            reinterpret_cast<const char*>(update->pixels),
            static_cast<int>(update->pixelDataLength));
    }

    bool queueCursorEvent = false;
    {
        std::lock_guard<std::mutex> lock(session->m_CursorUpdateMutex);
        session->m_PendingCursorUpdate = pending;
        if (!session->m_CursorUpdateEventQueued) {
            session->m_CursorUpdateEventQueued = true;
            queueCursorEvent = true;
        }
    }

    if (!queueCursorEvent) {
        return;
    }

    SDL_Event cursorEvent = {};
    cursorEvent.type = SDL_USEREVENT;
    cursorEvent.user.code = SDL_CODE_CURSOR_UPDATE;
    if (SDL_PushEvent(&cursorEvent) <= 0) {
        std::lock_guard<std::mutex> lock(session->m_CursorUpdateMutex);
        // Keep the latest mailbox value. A subsequent callback will enqueue
        // another wakeup after observing the cleared flag.
        session->m_CursorUpdateEventQueued = false;
    }
}

void Session::clDs5HapticsPcm(const LI_DS5_HAPTICS_PCM_FRAME* frame)
{
    Session* session = s_ActiveSession;
    if (session != nullptr && session->m_DualSenseHapticsRenderer != nullptr && frame != nullptr) {
        // submit() copies into a bounded queue before this receive callback returns.
        session->m_DualSenseHapticsRenderer->submit(*frame);
    }
}

void Session::clDs5HapticsState(std::uint16_t controllerNumber, const std::uint8_t* state)
{
    Session* session = s_ActiveSession;
    if (session != nullptr && session->m_DualSenseHapticsRenderer != nullptr) {
        // Accept on the same receive path as PCM. Device writes belong to the renderer worker.
        session->m_DualSenseHapticsRenderer->updateControl(controllerNumber, state);
    }
}

void Session::clDs5HapticsIrV2(const LI_DS5_HAPTICS_IR_FRAME_V2* frame)
{
    if (frame == nullptr) {
        return;
    }

    Session* session = s_ActiveSession;
    bool startedNative = false;
    if (session != nullptr && session->m_DualSenseHapticsRenderer != nullptr &&
        session->m_DualSenseHapticsRenderer->submit(*frame, startedNative)) {
        if (startedNative) {
            clRumble(frame->controllerNumber, 0, 0);
        }
        return;
    }

    // IR lanes preserve authored left/right intent, while SDL exposes the
    // common low/high-frequency motor model. Fold both lanes into spectral
    // energy here; device-specific renderers can replace this calibration.
    const auto output = dualsense_haptics::renderIrV2(*frame);
    clRumble(frame->controllerNumber, output.lowFrequency, output.highFrequency);
}

void Session::clResolutionChanged(uint32_t width, uint32_t height)
{
    // Invoked on moonlight-common-c's callback thread with the host's latest
    // resolution. The decoder must be recreated on the main thread.
    SDL_Event event = {};
    event.type = SDL_USEREVENT;
    event.user.code = SDL_CODE_RESOLUTION_CHANGED;
    event.user.data1 = (void*)(uintptr_t)width;
    event.user.data2 = (void*)(uintptr_t)height;
    event.user.windowID = s_ActiveSession->m_ConnectionGeneration.load();
    pushEventOrWarn(event);
}

void Session::clRumbleTriggers(uint16_t controllerNumber, uint16_t leftTrigger, uint16_t rightTrigger)
{
    // We push an event for the main thread to handle in order to properly synchronize
    // with the removal of game controllers that could result in our game controller
    // going away during this callback.
    SDL_Event rumbleEvent = {};
    rumbleEvent.type = SDL_USEREVENT;
    rumbleEvent.user.code = SDL_CODE_GAMECONTROLLER_RUMBLE_TRIGGERS;
    rumbleEvent.user.data1 = (void*)(uintptr_t)controllerNumber;
    rumbleEvent.user.data2 = (void*)(uintptr_t)((leftTrigger << 16) | rightTrigger);
    pushEventOrWarn(rumbleEvent);
}

void Session::clSetMotionEventState(uint16_t controllerNumber, uint8_t motionType, uint16_t reportRateHz)
{
    // We push an event for the main thread to handle in order to properly synchronize
    // with the removal of game controllers that could result in our game controller
    // going away during this callback.
    SDL_Event setMotionEventStateEvent = {};
    setMotionEventStateEvent.type = SDL_USEREVENT;
    setMotionEventStateEvent.user.code = SDL_CODE_GAMECONTROLLER_SET_MOTION_EVENT_STATE;
    setMotionEventStateEvent.user.data1 = (void*)(uintptr_t)controllerNumber;
    setMotionEventStateEvent.user.data2 = (void*)(uintptr_t)((motionType << 16) | reportRateHz);
    pushEventOrWarn(setMotionEventStateEvent);
}

void Session::clSetControllerLED(uint16_t controllerNumber, uint8_t r, uint8_t g, uint8_t b)
{
    // We push an event for the main thread to handle in order to properly synchronize
    // with the removal of game controllers that could result in our game controller
    // going away during this callback.
    SDL_Event setControllerLEDEvent = {};
    setControllerLEDEvent.type = SDL_USEREVENT;
    setControllerLEDEvent.user.code = SDL_CODE_GAMECONTROLLER_SET_CONTROLLER_LED;
    setControllerLEDEvent.user.data1 = (void*)(uintptr_t)controllerNumber;
    setControllerLEDEvent.user.data2 = (void*)(uintptr_t)(r << 16 | g << 8 | b);
    pushEventOrWarn(setControllerLEDEvent);
}

void Session::clSetAdaptiveTriggers(uint16_t controllerNumber, uint8_t eventFlags, uint8_t typeLeft, uint8_t typeRight, uint8_t *left, uint8_t *right){
    // We push an event for the main thread to handle in order to properly synchronize
    // with the removal of game controllers that could result in our game controller
    // going away during this callback.
    SDL_Event setControllerLEDEvent = {};
    setControllerLEDEvent.type = SDL_USEREVENT;
    setControllerLEDEvent.user.code = SDL_CODE_GAMECONTROLLER_SET_ADAPTIVE_TRIGGERS;
    setControllerLEDEvent.user.data1 = (void*)(uintptr_t)controllerNumber;

    // Based on the following SDL code:
    // https://github.com/libsdl-org/SDL/blob/120c76c84bbce4c1bfed4e9eb74e10678bd83120/test/testgamecontroller.c#L286-L307
    DualSenseOutputReport *state = (DualSenseOutputReport *) SDL_malloc(sizeof(DualSenseOutputReport));
    if (state == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_INPUT,
                     "Unable to allocate DualSense adaptive trigger report");
        return;
    }
    SDL_zero(*state);
    state->validFlag0 = (eventFlags & DS_EFFECT_RIGHT_TRIGGER) | (eventFlags & DS_EFFECT_LEFT_TRIGGER);
    state->rightTriggerEffectType = typeRight;
    SDL_memcpy(state->rightTriggerEffect, right, sizeof(state->rightTriggerEffect));
    state->leftTriggerEffectType = typeLeft;
    SDL_memcpy(state->leftTriggerEffect, left, sizeof(state->leftTriggerEffect));

    setControllerLEDEvent.user.data2 = (void *) state;
    if (SDL_PushEvent(&setControllerLEDEvent) <= 0) {
        SDL_LogError(SDL_LOG_CATEGORY_INPUT,
                     "Unable to queue DualSense adaptive trigger effect: %s",
                     SDL_GetError());
        SDL_free(state);
    }
}


bool Session::chooseDecoder(StreamingPreferences::VideoDecoderSelection vds,
                            StreamingPreferences::RendererSelection renderer,
                            SDL_Window* window, int videoFormat, int width, int height,
                            int frameRate, bool enableVsync, bool enableFramePacing, bool enableVideoEnhancement, bool ignoreAspectRatio, bool testOnly, IVideoDecoder*& chosenDecoder)
{
    return chooseDecoder(vds, renderer, window, videoFormat, width, height, frameRate, enableVsync,
                         false, enableFramePacing, enableVideoEnhancement, ignoreAspectRatio,
                         testOnly, chosenDecoder);
}

bool Session::chooseDecoder(StreamingPreferences::VideoDecoderSelection vds,
                            StreamingPreferences::RendererSelection renderer, SDL_Window* window,
                            int videoFormat, int width, int height, int frameRate, bool enableVsync,
                            bool enableVrr, bool enableFramePacing, bool enableVideoEnhancement,
                            bool ignoreAspectRatio, bool testOnly, IVideoDecoder*& chosenDecoder,
                            StreamingPreferences::VrrImplementation vrrImplementation,
                            int vrrLatencyMode, int vrrDisplayRefreshHz, bool smoothVrr)
{
    HangWatchdog::Stage hangStage("decoder initialization");
    DECODER_PARAMETERS params;

    // We should never have vsync enabled for test-mode.
    // It introduces unnecessary delay for renderers that may
    // block while waiting for a backbuffer swap.
    SDL_assert(!enableVsync || !testOnly);

    // The fork's VRR mode presents on arrival, so it never combines with
    // V-Sync waits. The Nonary pacer keeps V-Sync on but never frame pacing.
    SDL_assert(!enableVrr || !enableFramePacing);
    SDL_assert(!enableVrr || !enableVsync ||
               vrrImplementation == StreamingPreferences::VRR_IMPL_NONARY);

    params.width = width;
    params.height = height;
    params.frameRate = frameRate;
    params.videoFormat = videoFormat;
    params.window = window;
    params.enableVsync = enableVsync;
    params.enableVrr = enableVrr && !testOnly;
    params.vrrImplementation = vrrImplementation;
    params.vrrLatencyMode = vrrLatencyMode;
    params.vrrDisplayRefreshHz = vrrDisplayRefreshHz;
    params.smoothVrr = VrrPolicy::smoothEnabled(
        params.enableVrr, smoothVrr, vrrImplementation == StreamingPreferences::VRR_IMPL_NONARY);
    params.enableFramePacing = enableFramePacing;
    // Preserve the saved preference while making the effective decoder state
    // match the UI: video enhancement is unavailable with software decoding.
    params.enableVideoEnhancement = enableVideoEnhancement &&
                                    vds != StreamingPreferences::VDS_FORCE_SOFTWARE;
    params.ignoreAspectRatio = ignoreAspectRatio;
    params.testOnly = testOnly;
    params.vds = vds;
    params.renderer = renderer;

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "V-sync %s",
                enableVsync ? "enabled" : "disabled");

    // PyroWave never goes through FFmpeg or SLVideo: PyrowaveVideoDecoder owns
    // its Vulkan decode and presentation. Session only asks for this format
    // after PyrowaveVideoDecoder::preflight() has passed.
    if (videoFormat == VIDEO_FORMAT_PYROWAVE) {
        // The decoder checks every frame against the negotiated range and
        // follows the delivery model that the advertised capabilities chose.
        PyrowaveSessionContract contract;
        if (s_ActiveSession != nullptr) {
            contract.colorRange = s_ActiveSession->m_StreamConfig.colorRange;
            contract.hdrMode = s_ActiveSession->m_StreamConfig.hdrMode;
            contract.pullRenderer =
                (s_ActiveSession->m_VideoCallbacks.capabilities & CAPABILITY_PULL_RENDERER) != 0;
        }
        chosenDecoder = new PyrowaveVideoDecoder(testOnly, contract);
        if (chosenDecoder->initialize(&params)) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "PyroWave video decoder chosen");
            return true;
        }

        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Unable to load PyroWave decoder");
        delete chosenDecoder;
        chosenDecoder = nullptr;
        return false;
    }

#ifdef HAVE_SLVIDEO
    chosenDecoder = new SLVideoDecoder(testOnly);
    if (chosenDecoder->initialize(&params)) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "SLVideo video decoder chosen");
        return true;
    }
    else {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Unable to load SLVideo decoder");
        delete chosenDecoder;
        chosenDecoder = nullptr;
    }
#endif

#ifdef HAVE_FFMPEG
    chosenDecoder = new FFmpegVideoDecoder(testOnly);
    if (chosenDecoder->initialize(&params)) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "FFmpeg-based video decoder chosen");
        return true;
    }
    else {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Unable to load FFmpeg decoder");
        delete chosenDecoder;
        chosenDecoder = nullptr;
    }
#endif

#if !defined(HAVE_FFMPEG) && !defined(HAVE_SLVIDEO)
#error No video decoding libraries available!
#endif

    // If we reach this, we didn't initialize any decoders successfully
    return false;
}

int Session::drSetup(int videoFormat, int width, int height, int frameRate, void *, int)
{
    s_ActiveSession->m_ActiveVideoFormat = videoFormat;
    s_ActiveSession->m_ActiveVideoWidth = width;
    s_ActiveSession->m_ActiveVideoHeight = height;
    s_ActiveSession->m_ActiveVideoFrameRate = frameRate;

    // Defer decoder setup until we've started streaming so we
    // don't have to hide and show the SDL window (which seems to
    // cause pointer hiding to break on Windows).

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "Video stream is %dx%dx%d (format 0x%x)",
                width, height, frameRate, videoFormat);

    return 0;
}

void Session::markVideoReceived()
{
    Session* session = s_ActiveSession;
    if (session == nullptr) {
        return;
    }

    session->m_HasReceivedVideo = true;
    if (!session->m_ConnectionCancel &&
        session->m_RecoveryBudget.receivedHostFrame(RecoveryBudget::nowMs())) {
        session->m_RecoveryFrameReceived = true;
    }

    if (session->m_LiveResolutionAwaitingFirstFrame.exchange(false)) {
        SDL_Event event = {};
        event.type = SDL_USEREVENT;
        event.user.code = SDL_CODE_LIVE_RESOLUTION_FIRST_FRAME;
        event.user.data1 = (void*)(uintptr_t)session->m_ConnectionGeneration.load();
        pushEventOrWarn(event);
    }
}

int Session::drSubmitDecodeUnit(PDECODE_UNIT du)
{
    markVideoReceived();

    // Use a lock since we'll be yanking this decoder out
    // from underneath the session when we initiate destruction.
    // We need to destroy the decoder on the main thread to satisfy
    // some API constraints (like DXVA2). If we can't acquire it,
    // that means the decoder is about to be destroyed, so we can
    // safely return DR_OK and wait for the IDR frame request by
    // the decoder reinitialization code.

    if (SDL_TryLockMutex(s_ActiveSession->m_DecoderLock) == 0) {
        IVideoDecoder* decoder = s_ActiveSession->m_VideoDecoder;
        if (decoder != nullptr) {
            int ret = decoder->submitDecodeUnit(du);
            SDL_UnlockMutex(s_ActiveSession->m_DecoderLock);
            return ret;
        }
        else {
            SDL_UnlockMutex(s_ActiveSession->m_DecoderLock);
            return DR_OK;
        }
    }
    else {
        // Decoder is going away. Ignore anything coming in until
        // the lock is released.
        return DR_OK;
    }
}

void Session::getDecoderInfo(SDL_Window* window,
                             bool& isHardwareAccelerated, bool& isFullScreenOnly,
                             bool& isHdrSupported, QSize& maxResolution)
{
    IVideoDecoder* decoder;

    // Since AV1 support on the host side is in its infancy, let's not consider
    // _only_ a working AV1 decoder to be acceptable and still show the warning
    // dialog indicating lack of hardware decoding support.

    // Try an HEVC Main10 decoder first to see if we have HDR support
    if (chooseDecoder(StreamingPreferences::VDS_FORCE_HARDWARE,
                      StreamingPreferences::RS_PROBE_ONLY,
                      window, VIDEO_FORMAT_H265_MAIN10, 1920, 1080, 60,
                      false, false, false, false, true, decoder)) {
        isHardwareAccelerated = decoder->isHardwareAccelerated();
        isFullScreenOnly = decoder->isAlwaysFullScreen();
        isHdrSupported = decoder->isHdrSupported();
        maxResolution = decoder->getDecoderMaxResolution();
        delete decoder;

        return;
    }

    // Try an AV1 Main10 decoder next to see if we have HDR support
    if (chooseDecoder(StreamingPreferences::VDS_FORCE_HARDWARE,
                      StreamingPreferences::RS_PROBE_ONLY,
                      window, VIDEO_FORMAT_AV1_MAIN10, 1920, 1080, 60,
                      false, false, false, false, true, decoder)) {
        // If we've got a working AV1 Main 10-bit decoder, we'll enable the HDR checkbox
        // but we will still continue probing to get other attributes for HEVC or H.264
        // decoders. See the AV1 comment at the top of the function for more info.
        isHdrSupported = decoder->isHdrSupported();
        delete decoder;
    }
    else {
        // If we found no hardware decoders with HDR, check for a renderer
        // that supports HDR rendering with software decoded frames.
        if (chooseDecoder(StreamingPreferences::VDS_FORCE_SOFTWARE,
                          StreamingPreferences::RS_PROBE_ONLY,
                          window, VIDEO_FORMAT_H265_MAIN10, 1920, 1080, 60,
                          false, false, false, false, true, decoder) ||
            chooseDecoder(StreamingPreferences::VDS_FORCE_SOFTWARE,
                          StreamingPreferences::RS_PROBE_ONLY,
                          window, VIDEO_FORMAT_AV1_MAIN10, 1920, 1080, 60,
                          false, false, false, false, true, decoder)) {
            isHdrSupported = decoder->isHdrSupported();
            delete decoder;
        }
        else {
            // We weren't compiled with an HDR-capable renderer or we don't
            // have the required GPU driver support for any HDR renderers.
            isHdrSupported = false;
        }
    }

    // Try a regular hardware accelerated HEVC decoder now
    if (chooseDecoder(StreamingPreferences::VDS_FORCE_HARDWARE,
                      StreamingPreferences::RS_PROBE_ONLY,
                      window, VIDEO_FORMAT_H265, 1920, 1080, 60,
                      false, false, false, false, true, decoder)) {
        isHardwareAccelerated = decoder->isHardwareAccelerated();
        isFullScreenOnly = decoder->isAlwaysFullScreen();
        maxResolution = decoder->getDecoderMaxResolution();
        delete decoder;

        return;
    }


#if 0 // See AV1 comment at the top of this function
    if (chooseDecoder(StreamingPreferences::VDS_FORCE_HARDWARE,
                      StreamingPreferences::RS_PROBE_ONLY,
                      window, VIDEO_FORMAT_AV1_MAIN8, 1920, 1080, 60,
                      false, false, false, false, true, decoder)) {
        isHardwareAccelerated = decoder->isHardwareAccelerated();
        isFullScreenOnly = decoder->isAlwaysFullScreen();
        maxResolution = decoder->getDecoderMaxResolution();
        delete decoder;

        return;
    }
#endif

    // If we still didn't find a hardware decoder, try H.264 now.
    // This will fall back to software decoding, so it should always work.
    if (chooseDecoder(StreamingPreferences::VDS_AUTO,
                      StreamingPreferences::RS_PROBE_ONLY,
                      window, VIDEO_FORMAT_H264, 1920, 1080, 60,
                      false, false, false, false, true, decoder)) {
        isHardwareAccelerated = decoder->isHardwareAccelerated();
        isFullScreenOnly = decoder->isAlwaysFullScreen();
        maxResolution = decoder->getDecoderMaxResolution();
        delete decoder;

        return;
    }

    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "Failed to find ANY working H.264 or HEVC decoder!");
}

Session::DecoderAvailability
Session::getDecoderAvailability(SDL_Window* window,
                                StreamingPreferences::VideoDecoderSelection vds,
                                int videoFormat, int width, int height, int frameRate)
{
    IVideoDecoder* decoder;

    if (!chooseDecoder(vds,
                       StreamingPreferences::RS_PROBE_ONLY,
                       window, videoFormat, width, height, frameRate,
                       false, false, false, false, true, decoder)) {
        return DecoderAvailability::None;
    }

    bool hw = decoder->isHardwareAccelerated();

    delete decoder;

    return hw ? DecoderAvailability::Hardware : DecoderAvailability::Software;
}

bool Session::populateDecoderProperties(SDL_Window* window)
{
    IVideoDecoder* decoder;

    // NB: We pass the real renderer selection rather than RS_PROBE_ONLY
    // here because this is operating on the real streaming window, and
    // instantiating Metal or AVSBDL renderers can interfere with MoltenVK's
    // attempt to change the window's colorspace, causing washed out colors.
    if (!chooseDecoder(m_Preferences->videoDecoderSelection,
                       m_Preferences->rendererSelection,
                       window,
                       m_SupportedVideoFormats.first(),
                       m_StreamConfig.width,
                       m_StreamConfig.height,
                       m_StreamConfig.fps,
                       false, false, false, false, true, decoder)) {
        return false;
    }

    m_VideoCallbacks.capabilities = decoder->getDecoderCapabilities();
    if (m_PyrowaveRequested) {
        // One capability set covers both PyroWave and its fallback codec.
        m_VideoCallbacks.capabilities =
            PyrowaveVideoDecoder::advertisedCapabilities(m_VideoCallbacks.capabilities);
    }
    if (m_VideoCallbacks.capabilities & CAPABILITY_PULL_RENDERER) {
        // It is an error to pass a push callback when in pull mode
        m_VideoCallbacks.submitDecodeUnit = nullptr;
    }
    else {
        m_VideoCallbacks.submitDecodeUnit = drSubmitDecodeUnit;
    }

    if (Utils::getEnvironmentVariableOverride("COLOR_SPACE_OVERRIDE", &m_StreamConfig.colorSpace)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Using colorspace override: %d",
                    m_StreamConfig.colorSpace);
    }
    else {
        m_StreamConfig.colorSpace = decoder->getDecoderColorspace();
    }

    if (Utils::getEnvironmentVariableOverride("COLOR_RANGE_OVERRIDE", &m_StreamConfig.colorRange)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Using color range override: %d",
                    m_StreamConfig.colorRange);
    }
    else {
        m_StreamConfig.colorRange = decoder->getDecoderColorRange();
    }

    if (decoder->isAlwaysFullScreen()) {
        m_IsFullScreen = true;
    }

    delete decoder;

    return true;
}

Session::Session(NvComputer* computer, NvApp& app, StreamingPreferences* preferences,
                 QString launchDisplayName, std::optional<bool> launchUseVdd)
    : m_Preferences(preferences ? preferences : StreamingPreferences::get()),
      m_IsFullScreen(m_Preferences->windowMode != StreamingPreferences::WM_WINDOWED ||
                     !WMUtils::isRunningDesktopEnvironment()),
      m_Computer(computer), m_App(app), m_LaunchDisplayName(std::move(launchDisplayName)),
      m_LaunchUseVdd(launchUseVdd), m_Window(nullptr), m_VideoDecoder(nullptr),
      m_DecoderLock(SDL_CreateMutex()), m_AudioMuted(false), m_QtWindow(nullptr),
      m_WaylandStreamWindow(nullptr), m_WaylandOverlayShortcutPressed(false),
      m_UnexpectedTermination(true), // Failure prior to streaming is unexpected
      m_InputHandler(nullptr), m_MouseEmulationRefCount(0), m_FlushingWindowEventsRef(0),
      m_ShouldExit(false), m_ConnectionInterrupted(false), m_SuppressConnectionErrorDialog(false),
      m_HasReceivedVideo(false), m_LastTerminationErrorCode(0), m_AsyncConnectionSuccess(false),
      m_LastClientSdrWhiteNits(0.0f), m_PortTestResults(0), m_OpusDecoder(nullptr),
      m_AudioRenderer(nullptr), m_DualSenseHapticsRenderer(nullptr), m_AudioSampleCount(0),
      m_DropAudioEndTime(0), m_MenuPanel(nullptr), m_DeferCaptureRestore(false),
      m_PendingMicToggle(false),
#ifdef MOONLIGHT_ENABLE_FUNCTION_TESTS
      m_StylusReplayTest(nullptr), m_WasCapturedBeforeStylusReplayPanel(false),
#endif
      m_LastAbrFeedbackTicks(0), m_AbrRuntime(std::make_shared<SunshineAbrRuntime>()),
      m_Toast(nullptr), m_FileMappingState(OverlayMenuPanel::FileMappingState::Unknown),
      m_FileMappingDetail(tr("Checking")), m_FileMappingToast(), m_FileMappingToastPending(false),
      m_FileMappingProbeState(nullptr), m_FileMappingMountState(nullptr), m_FileMappingMountPath(),
      m_FileMappingSessionId(QUuid::createUuid().toString(QUuid::WithoutBraces)),
      m_MenuCloseTicks(0), m_MicStream(nullptr)
{
    m_ClipboardHelper = nullptr;
    connect(
        m_Preferences, &StreamingPreferences::enableSunshineAbrChanged, this,
        [runtime = m_AbrRuntime, preferences = m_Preferences] {
            if (!preferences->enableSunshineAbr) {
                runtime->stop();
            }
        },
        Qt::DirectConnection);
    connect(
        m_Preferences, &StreamingPreferences::enableSunshineAbrChanged, this,
        [this] {
            if (!m_Preferences->enableSunshineAbr) {
                stopSunshineAbr();
            }
        },
        Qt::QueuedConnection);
}

Session::~Session()
{
    // NB: This may not get destroyed for a long time! Don't put any non-trivial cleanup here.
    // Use Session::exec() or DeferredSessionCleanupTask instead.

    if (m_ClipboardHelper != nullptr) {
        stopClipboardHelper();
    }

    if (m_UsbTunnel != nullptr) {
        m_UsbTunnel->disconnect(this);
        m_UsbTunnel->stop();
        delete m_UsbTunnel;
        m_UsbTunnel = nullptr;
    }

    if (m_UsbLocalServer != nullptr) {
        m_UsbLocalServer->stop();
        delete m_UsbLocalServer;
        m_UsbLocalServer = nullptr;
    }

    delete m_DualSenseHapticsRenderer;
    m_DualSenseHapticsRenderer = nullptr;

    SDL_DestroyMutex(m_DecoderLock);
}

void Session::updateRemoteUsbMenuState()
{
    if (m_MenuPanel == nullptr) {
        return;
    }

    m_MenuPanel->updateRemoteUsbState(
        m_Preferences->usbForwardingEnabled, m_RemoteUsbState,
        m_RemoteUsbDevices, m_RemoteUsbActiveDeviceId, m_RemoteUsbDetail);
}

void Session::refreshRemoteUsbDevices()
{
    m_RemoteUsbDevices.clear();

    if (m_Preferences->usbForwardingEnabled) {
        /* Only shared (bound) devices can be forwarded, so the overlay lists
         * exactly those. Binding itself is a desktop-side, elevated action. */
        const QVariantList shared = UsbForwardingBackend::get()->devices();
        for (const QVariant& entry : shared) {
            const QVariantMap device = entry.toMap();
            if (!device.value(QStringLiteral("isBound")).toBool() ||
                !device.value(QStringLiteral("isConnected")).toBool()) {
                continue;
            }
            // Linux：共享后端口上被换成另一台设备（busid 相同、身份不符）
            // 时禁止转发，避免张冠李戴；isReplaced 仅 Linux 后端产生。
            if (device.value(QStringLiteral("isReplaced")).toBool()) {
                continue;
            }
            OverlayMenuPanel::RemoteUsbDevice menuDevice;
            menuDevice.id = device.value(QStringLiteral("busId")).toString();
            if (menuDevice.id.isEmpty()) {
                continue;
            }
            menuDevice.label = device.value(QStringLiteral("description")).toString();
            if (menuDevice.label.isEmpty()) {
                menuDevice.label = tr("USB device");
            }
            menuDevice.detail = device.value(QStringLiteral("vidPid")).toString().toUpper();
            menuDevice.supported = device.value(QStringLiteral("isSupported")).toBool();
            m_RemoteUsbDevices.push_back(std::move(menuDevice));
        }
    }

    if (m_RemoteUsbState != OverlayMenuPanel::RemoteUsbState::Open &&
        m_RemoteUsbState != OverlayMenuPanel::RemoteUsbState::Opening &&
        m_RemoteUsbState != OverlayMenuPanel::RemoteUsbState::Stopping) {
        if (!m_Preferences->usbForwardingEnabled) {
            m_RemoteUsbState = OverlayMenuPanel::RemoteUsbState::Unavailable;
            m_RemoteUsbDetail = tr("Unavailable");
        } else if (m_RemoteUsbDevices.empty()) {
            m_RemoteUsbState = OverlayMenuPanel::RemoteUsbState::Available;
            m_RemoteUsbDetail = tr("No shared devices");
        } else {
            m_RemoteUsbState = OverlayMenuPanel::RemoteUsbState::Available;
            m_RemoteUsbDetail = tr("%1 available").arg(m_RemoteUsbDevices.size());
        }
    }

    updateRemoteUsbMenuState();
}

void Session::enumerateRemoteUsb()
{
    if (!m_Preferences->usbForwardingEnabled) {
        refreshRemoteUsbDevices();
        return;
    }
    // Refreshing the list must not hide the active operation or its Stop action.
    if (m_RemoteUsbState != OverlayMenuPanel::RemoteUsbState::Open &&
        m_RemoteUsbState != OverlayMenuPanel::RemoteUsbState::Opening &&
        m_RemoteUsbState != OverlayMenuPanel::RemoteUsbState::Stopping) {
        m_RemoteUsbState = OverlayMenuPanel::RemoteUsbState::Discovering;
        m_RemoteUsbDetail = tr("Scanning");
    }
    updateRemoteUsbMenuState();

    UsbForwardingBackend* backend = UsbForwardingBackend::get();
    /* devicesChanged is emitted on the Qt thread once the probe finishes. */
    connect(backend, &UsbForwardingBackend::devicesChanged,
            this, &Session::refreshRemoteUsbDevices,
            static_cast<Qt::ConnectionType>(Qt::QueuedConnection |
                                            Qt::UniqueConnection));
    backend->refresh();
}

void Session::startRemoteUsb(const QString &deviceId)
{
    if (!m_Preferences->usbForwardingEnabled || deviceId.isEmpty()) {
        return;
    }
    if (m_UsbTunnel != nullptr || m_UsbCapabilityPending) {
        showStreamingToast(tr("Another USB device is already being forwarded."),
                           3000);
        return;
    }

    bool supported = false;
    for (const auto& device : m_RemoteUsbDevices) {
        if (device.id == deviceId) {
            supported = device.supported;
            break;
        }
    }
    if (!supported) {
        showStreamingToast(tr("This USB device cannot be forwarded."), 3000);
        return;
    }

    UsbForwarding::TunnelConfig config;
    config.busId = deviceId.toUtf8();

    IdentityManager* identity = IdentityManager::get();
    if (identity == nullptr || m_Computer == nullptr) {
        showStreamingToast(tr("USB forwarding is unavailable for this host."),
                           3000);
        return;
    }
    NvAddress address;
    uint16_t httpsPort;
    QString uuid;
    {
        QReadLocker locker(&m_Computer->lock);
        address = m_Computer->activeAddress;
        httpsPort = m_Computer->activeHttpsPort;
        uuid = m_Computer->uuid;
        config.host = m_Computer->activeAddress.address();
        config.pinnedServerCertificate = m_Computer->serverCert;
    }
    config.sslConfiguration = identity->getSslConfig();

    m_RemoteUsbActiveDeviceId = deviceId;
    m_RemoteUsbState = OverlayMenuPanel::RemoteUsbState::Opening;
    m_RemoteUsbDetail = tr("Checking host USB forwarding support");
    m_UsbCapabilityPending = true;
    const auto generation = ++m_UsbCapabilityGeneration;
    updateRemoteUsbMenuState();

    struct Result {
        std::optional<UsbForwarding::Capability> capability;
        bool hostUpdateRequired = false;
        QString localError;
    };
    auto result = std::make_shared<Result>();
    // Capture a connection snapshot, never Session or NvComputer, on the worker.
    auto worker = QThread::create([result, address, httpsPort, uuid,
                                  certificate = config.pinnedServerCertificate] {
        result->localError = UsbForwardingEnvironment::readinessError(
            UsbForwardingEnvironment::probeServices());
        if (!result->localError.isEmpty()) return;
        try {
            NvHTTP http(address, httpsPort, certificate, true, nullptr, uuid);
            result->capability = http.getUsbForwardingCapability();
        } catch (const QtNetworkReplyException& error) {
            result->hostUpdateRequired = error.getError() == QNetworkReply::ContentNotFoundError;
        } catch (const std::exception&) {
            // Never surface/log a response body that could contain credentials.
        }
    });
    connect(worker, &QThread::finished, this,
            [this, result, generation, config = std::move(config)]() mutable {
        if (generation != m_UsbCapabilityGeneration) return;
        m_UsbCapabilityPending = false;
        if (!m_Preferences->usbForwardingEnabled) {
            teardownUsbTunnel();
            return;
        }
        if (!result->localError.isEmpty() || !result->capability || !result->capability->available) {
            const QString message = !result->localError.isEmpty() ? result->localError : result->hostUpdateRequired
                ? tr("Update Sunshine to use automatic USB forwarding setup.")
                : !result->capability ? tr("Could not check host USB forwarding. Try again.")
                : result->capability->reason == QStringLiteral("disabled")
                    ? tr("Enable USB forwarding in Sunshine settings and restart the host.")
                    : tr("Host USB forwarding is unavailable. Check its driver and settings.");
            teardownUsbTunnel();
            m_RemoteUsbDetail = message;
            updateRemoteUsbMenuState();
            showStreamingToast(message, 5000);
            return;
        }
        config.port = result->capability->port;
        config.sessionToken = result->capability->token;
        startConfiguredRemoteUsb(std::move(config));
    });
    connect(worker, &QThread::finished, worker, &QObject::deleteLater);
    worker->start();
}

void Session::startConfiguredRemoteUsb(UsbForwarding::TunnelConfig config)
{
#ifdef Q_OS_DARWIN
    /* macOS has no resident USB/IP service: spawn the bundled moonlight-usbd
     * for this device and point the tunnel at its ephemeral loopback port.
     * Spawned on the Session thread with blocking waits (like the clipboard
     * helper), never on the capability worker above. */
    m_UsbLocalServer = new UsbForwardingLocalServer();
    quint16 helperPort = 0;
    QString helperError;
    if (!m_UsbLocalServer->start({QString::fromUtf8(config.busId)},
                                 &helperPort, &helperError)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "USB helper failed to start: %s",
                    helperError.toUtf8().constData());
        const QString message = helperError.contains(QLatin1String("device_occupied"))
                ? tr("This USB device is in use by macOS and cannot be forwarded.")
                : helperError.contains(QLatin1String("device_not_found"))
                      ? tr("The USB device was unplugged. Refresh the list and try again.")
                      : tr("Could not start the local USB sharing service.");
        delete m_UsbLocalServer;
        m_UsbLocalServer = nullptr;
        teardownUsbTunnel();
        m_RemoteUsbDetail = message;
        updateRemoteUsbMenuState();
        showStreamingToast(message, 5000);
        return;
    }
    config.localHost = QStringLiteral("127.0.0.1");
    config.localPort = helperPort;
#endif

    m_RemoteUsbDetail = tr("Connecting");
    updateRemoteUsbMenuState();
    m_UsbTunnel = new UsbForwarding::Tunnel(std::move(config), this);
    connect(m_UsbTunnel, &UsbForwarding::Tunnel::forwarding, this, [this] {
        m_RemoteUsbState = OverlayMenuPanel::RemoteUsbState::Open;
        m_RemoteUsbDetail = tr("Connected");
        updateRemoteUsbMenuState();
        showStreamingToast(tr("USB tunnel connected. Check device availability on the host."), 4000);
    });
    connect(m_UsbTunnel, &UsbForwarding::Tunnel::finished,
            this, [this](const QString& message) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "USB tunnel finished: %s",
                    message.toUtf8().constData());
        if (!message.isEmpty()) {
            showStreamingToast(message, 4000);
        }
        teardownUsbTunnel();
    });

    QString startError;
    if (!m_UsbTunnel->start(&startError)) {
        showStreamingToast(startError, 4000);
        teardownUsbTunnel();
    }
}

void Session::stopRemoteUsb()
{
    if (m_UsbTunnel == nullptr && !m_UsbCapabilityPending) {
        return;
    }
    m_RemoteUsbState = OverlayMenuPanel::RemoteUsbState::Stopping;
    m_RemoteUsbDetail = tr("Releasing");
    updateRemoteUsbMenuState();
    teardownUsbTunnel();
}

void Session::teardownUsbTunnel()
{
    ++m_UsbCapabilityGeneration;
    m_UsbCapabilityPending = false;
    if (m_UsbTunnel != nullptr) {
        m_UsbTunnel->disconnect(this);
        m_UsbTunnel->stop();
        m_UsbTunnel->deleteLater();
        m_UsbTunnel = nullptr;
    }
    if (m_UsbLocalServer != nullptr) {
        m_UsbLocalServer->stop();
        delete m_UsbLocalServer;
        m_UsbLocalServer = nullptr;
    }
    m_RemoteUsbActiveDeviceId.clear();
    m_RemoteUsbState = OverlayMenuPanel::RemoteUsbState::Available;
    refreshRemoteUsbDevices();
}

void Session::prioritizeVideoFormats(SupportedVideoFormatList& formats,
                                     StreamingPreferences::VideoCodecConfig codec,
                                     SDL_Window* testWindow, bool enableHdr, bool enableYuv444,
                                     int width, int height, int frameRate,
                                     const QString& gfeVersion)
{
    if (codec == StreamingPreferences::VCC_FORCE_PYROWAVE) {
        // The formats below are the automatic fallback if the host doesn't
        // negotiate PyroWave. Keep them in the same order as Automatic.
        codec = StreamingPreferences::VCC_AUTO;
    }

    switch (codec) {
    case StreamingPreferences::VCC_AUTO: {
        auto hevcAvailability = getDecoderAvailability(
            testWindow, m_Preferences->videoDecoderSelection,
            enableYuv444 ? (enableHdr ? VIDEO_FORMAT_H265_REXT10_444 : VIDEO_FORMAT_H265_REXT8_444)
                         : (enableHdr ? VIDEO_FORMAT_H265_MAIN10 : VIDEO_FORMAT_H265),
            width, height, frameRate);
        if (hevcAvailability == DecoderAvailability::None && enableHdr) {
            formats.removeByMask(VIDEO_FORMAT_MASK_H265 & VIDEO_FORMAT_MASK_10BIT);
            const auto av1Availability = getDecoderAvailability(
                testWindow, m_Preferences->videoDecoderSelection,
                enableYuv444 ? VIDEO_FORMAT_AV1_HIGH10_444 : VIDEO_FORMAT_AV1_MAIN10, width, height,
                frameRate);
            if (av1Availability == DecoderAvailability::None) {
                formats.removeByMask(VIDEO_FORMAT_MASK_AV1 & VIDEO_FORMAT_MASK_10BIT);
                SDL_assert(!(static_cast<int>(formats) & VIDEO_FORMAT_MASK_10BIT));
                hevcAvailability = getDecoderAvailability(
                    testWindow, m_Preferences->videoDecoderSelection,
                    enableYuv444 ? VIDEO_FORMAT_H265_REXT8_444 : VIDEO_FORMAT_H265, width, height,
                    frameRate);
            }
        }

        if (hevcAvailability != DecoderAvailability::Hardware &&
            !(m_Preferences->videoDecoderSelection == StreamingPreferences::VDS_FORCE_SOFTWARE &&
              enableHdr)) {
            formats.deprioritizeByMask(VIDEO_FORMAT_MASK_H265);
        }

        if (hevcAvailability == DecoderAvailability::Hardware
#if !defined(Q_OS_WIN32) &&                                                                        \
    (!(defined(Q_OS_UNIX) && !defined(Q_OS_DARWIN)) || defined(Q_PROCESSOR_X86))
            || !enableHdr
#endif
        ) {
            formats.deprioritizeByMask(VIDEO_FORMAT_MASK_AV1);
        } else if (!enableHdr &&
                   getDecoderAvailability(
                       testWindow, m_Preferences->videoDecoderSelection,
                       enableYuv444 ? VIDEO_FORMAT_AV1_HIGH8_444 : VIDEO_FORMAT_AV1_MAIN8, width,
                       height, frameRate) != DecoderAvailability::Hardware) {
            formats.deprioritizeByMask(VIDEO_FORMAT_MASK_AV1);
        }

#ifdef Q_OS_DARWIN
        {
            const QVector<int> version = NvHTTP::parseQuad(gfeVersion);
            if (version.isEmpty() || version[0] < 3 || (version[0] == 3 && version[1] < 11)) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "Disabling HEVC on macOS due to old GFE version");
                formats.removeByMask(VIDEO_FORMAT_MASK_H265);
            }
        }
#else
        Q_UNUSED(gfeVersion);
#endif
        break;
    }
    case StreamingPreferences::VCC_FORCE_H264:
        formats.removeByMask(~VIDEO_FORMAT_MASK_H264);
        break;
    case StreamingPreferences::VCC_FORCE_HEVC:
    case StreamingPreferences::VCC_FORCE_HEVC_HDR_DEPRECATED:
        formats.removeByMask(~VIDEO_FORMAT_MASK_H265);
        break;
    case StreamingPreferences::VCC_FORCE_AV1:
        formats.removeByMask(~(VIDEO_FORMAT_MASK_AV1 | VIDEO_FORMAT_MASK_H265));
        break;
    case StreamingPreferences::VCC_FORCE_PYROWAVE:
        SDL_assert(false);
        break;
    }

    if (!enableYuv444) {
        formats.removeByMask(VIDEO_FORMAT_MASK_YUV444);
    } else {
        formats.deprioritizeByMask(~VIDEO_FORMAT_MASK_YUV444);
    }

    if (!enableHdr) {
        formats.removeByMask(VIDEO_FORMAT_MASK_10BIT);
    } else {
        formats.deprioritizeByMask(~VIDEO_FORMAT_MASK_10BIT);
    }
}

void Session::applyVideoFormatServerRestrictions(SupportedVideoFormatList& formats,
                                                 int serverCodecModeSupport, int maxLumaPixelsHEVC,
                                                 StreamingPreferences::VideoCodecConfig codec)
{
    if (formats & VIDEO_FORMAT_MASK_AV1) {
        if (formats.maskByServerCodecModes(serverCodecModeSupport & SCM_MASK_AV1) == 0) {
            formats.removeByMask(VIDEO_FORMAT_MASK_AV1);
        } else if (codec == StreamingPreferences::VCC_FORCE_AV1) {
            formats.removeByMask(~VIDEO_FORMAT_MASK_AV1);
        }
    }

    if (maxLumaPixelsHEVC == 0) {
        formats.removeByMask(VIDEO_FORMAT_MASK_H265);
    }
}

bool Session::initialize(QQuickWindow* qtWindow)
{
    m_QtWindow = qtWindow;
    m_RequestedStreamConfiguration.codec = m_Preferences->videoCodecConfig;
    m_RequestedStreamConfiguration.hdrMode =
        m_Preferences->enableHdr ? static_cast<int>(m_Preferences->hdrMode) : 0;
    m_RequestedStreamConfiguration.audioConfig = m_Preferences->audioConfig;
#ifdef Q_OS_WIN32
    // Capture this on the Qt thread. The launch request is assembled later on
    // a worker thread, where reading QWindow/QScreen state would be unsafe.
    if (m_QtWindow != nullptr && m_QtWindow->screen() != nullptr) {
        m_ClientDisplayName = m_QtWindow->screen()->name();
    }
#endif

    // SDL reads this hint when the video subsystem initializes. Configure it for
    // each session so preference changes take effect on the next stream without
    // restarting Moonlight. This hint makes sens only on macOS currently.
    bool nativeTouchpadEnabled = m_Preferences->enableNativeTouchpad;
    SDL_SetHint(SDL_HINT_TRACKPAD_IS_TOUCH_ONLY, nativeTouchpadEnabled ? "1" : "0");

#ifdef Q_OS_DARWIN
    if (qEnvironmentVariableIntValue("I_WANT_BUGGY_FULLSCREEN") == 0) {
        // If we have a notch and the user specified one of the two native display modes
        // (notched or notchless), override the fullscreen mode to ensure it works as expected.
        // - SDL_HINT_VIDEO_MAC_FULLSCREEN_SPACES=0 will place the video underneath the notch
        // - SDL_HINT_VIDEO_MAC_FULLSCREEN_SPACES=1 will place the video below the notch
        bool shouldUseFullScreenSpaces = m_Preferences->windowMode != StreamingPreferences::WM_FULLSCREEN;
        SDL_DisplayMode desktopMode;
        SDL_Rect safeArea;
        for (int displayIndex = 0; StreamUtils::getNativeDesktopMode(displayIndex, &desktopMode, &safeArea); displayIndex++) {
            // Check if this display has a notch (safeArea != desktopMode)
            if (desktopMode.h != safeArea.h || desktopMode.w != safeArea.w) {
                // Check if we're trying to stream at the full native resolution (including notch)
                if (m_Preferences->width == desktopMode.w && m_Preferences->height == desktopMode.h) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "Overriding default fullscreen mode for native fullscreen resolution");
                    shouldUseFullScreenSpaces = false;
                    break;
                }
                else if (m_Preferences->width == safeArea.w && m_Preferences->height == safeArea.h) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "Overriding default fullscreen mode for native safe area resolution");
                    shouldUseFullScreenSpaces = true;
                    break;
                }
            }
        }

        // Using modesetting on modern versions of macOS is extremely unreliable
        // and leads to hangs, deadlocks, and other nasty stuff. The only time
        // people seem to use it is to get the full screen on notched Macs,
        // which setting SDL_HINT_VIDEO_MAC_FULLSCREEN_SPACES=1 also accomplishes
        // with much less headache.
        //
        // https://github.com/moonlight-stream/moonlight-qt/issues/973
        // https://github.com/moonlight-stream/moonlight-qt/issues/999
        // https://github.com/moonlight-stream/moonlight-qt/issues/1211
        // https://github.com/moonlight-stream/moonlight-qt/issues/1218
        SDL_SetHint(SDL_HINT_VIDEO_MAC_FULLSCREEN_SPACES, shouldUseFullScreenSpaces ? "1" : "0");
    }
#endif

    if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "SDL_InitSubSystem(SDL_INIT_VIDEO) failed: %s",
                     SDL_GetError());
        return false;
    }

    // Stop text input. SDL enables it by default
    // when we initialize the video subsystem, but this
    // causes an IME popup when certain keys are held down
    // on macOS.
    SDL_StopTextInput();

    LiInitializeStreamConfiguration(&m_StreamConfig);
    m_StreamConfig.width = m_Preferences->width;
    m_StreamConfig.height = m_Preferences->height;

    // 应用分辨率缩放
    if (m_Preferences->streamResolutionScale && m_Preferences->streamResolutionScaleRatio != 100) {
        int scaledWidth = m_StreamConfig.width * m_Preferences->streamResolutionScaleRatio / 100;
        int scaledHeight = m_StreamConfig.height * m_Preferences->streamResolutionScaleRatio / 100;
        // 确保缩放后的分辨率是8的倍数
        m_StreamConfig.width = (scaledWidth / 8) * 8;
        m_StreamConfig.height = (scaledHeight / 8) * 8;
    }

    int x, y, width, height;
    getWindowDimensions(x, y, width, height);

    // Create a hidden window to use for decoder initialization tests
    SDL_Window* testWindow = StreamUtils::createTestWindow();
    if (!testWindow) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Failed to create window for hardware decode test: %s",
                     SDL_GetError());
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        return false;
    }

    qInfo() << "Server GPU:" << m_Computer->gpuModel;
    qInfo() << "Server GFE version:" << m_Computer->gfeVersion;

    LiInitializeVideoCallbacks(&m_VideoCallbacks);
    m_VideoCallbacks.setup = drSetup;

    m_StreamConfig.fps = m_Preferences->fps;

    // On a fractional refresh rate (119.88 Hz shows as 120), ask the host to
    // capture at exactly the panel's rate when the user picked its rounded
    // rate. Otherwise every 120 FPS frame queues a little longer for a
    // 119.88 Hz panel until one is dropped. Hosts that don't support it ignore
    // it; the stream window opens on the GUI window's display.
    if (m_QtWindow != nullptr) {
        uint32_t refreshNumerator = 0;
        uint32_t refreshDenominator = 0;
        if (StreamUtils::getExactNativeWindowRefreshRate(
                reinterpret_cast<void*>(m_QtWindow->winId()), &refreshNumerator,
                &refreshDenominator)) {
            m_StreamConfig.clientRefreshRateX100 = FramePacing::clientRefreshRateX100(
                m_StreamConfig.fps, refreshNumerator, refreshDenominator);
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Display refresh rate %u/%u Hz; requesting %d FPS%s", refreshNumerator,
                        refreshDenominator, m_StreamConfig.fps,
                        m_StreamConfig.clientRefreshRateX100 != 0
                            ? qPrintable(QStringLiteral(" at %1 FPS exactly")
                                             .arg(m_StreamConfig.clientRefreshRateX100 / 100.0))
                            : "");
        }
    }
    m_StreamConfig.bitrate = m_Preferences->bitrateKbps;
    m_StreamConfig.videoFecPercentage = m_Preferences->fecPercentage;

#ifndef STEAM_LINK
    // Opt-in to all encryption features if we detect that the platform
    // has AES cryptography acceleration instructions and more than 2 cores.
    if (StreamUtils::hasFastAes() && SDL_GetCPUCount() > 2) {
        m_StreamConfig.encryptionFlags = ENCFLG_ALL;
    }
    else {
        // Enable audio encryption as long as we're not on Steam Link.
        // That hardware can hardly handle Opus decoding at all.
        m_StreamConfig.encryptionFlags = ENCFLG_AUDIO;
    }
#endif

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Video bitrate: %d kbps",
                m_StreamConfig.bitrate);

    RAND_bytes(reinterpret_cast<unsigned char*>(m_StreamConfig.remoteInputAesKey),
               sizeof(m_StreamConfig.remoteInputAesKey));

    // Only the first 4 bytes are populated in the RI key IV
    RAND_bytes(reinterpret_cast<unsigned char*>(m_StreamConfig.remoteInputAesIv), 4);

    switch (m_Preferences->audioConfig)
    {
    case StreamingPreferences::AC_STEREO:
        m_StreamConfig.audioConfiguration = AUDIO_CONFIGURATION_STEREO;
        break;
    case StreamingPreferences::AC_51_SURROUND:
        m_StreamConfig.audioConfiguration = AUDIO_CONFIGURATION_51_SURROUND;
        break;
    case StreamingPreferences::AC_71_SURROUND:
        m_StreamConfig.audioConfiguration = AUDIO_CONFIGURATION_71_SURROUND;
        break;
    case StreamingPreferences::AC_714_SURROUND:
        m_StreamConfig.audioConfiguration = AUDIO_CONFIGURATION_714_SURROUND;
        break;
    }

    m_StreamConfig.enableMic = m_Preferences->enableMicrophone;

    LiInitializeAudioCallbacks(&m_AudioCallbacks);
    m_AudioCallbacks.init = arInit;
    m_AudioCallbacks.cleanup = arCleanup;
    m_AudioCallbacks.decodeAndPlaySample = arDecodeAndPlaySample;
    m_AudioCallbacks.capabilities = getAudioRendererCapabilities(m_StreamConfig.audioConfiguration);

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Audio channel count: %d",
                CHANNEL_COUNT_FROM_AUDIO_CONFIGURATION(m_StreamConfig.audioConfiguration));
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Audio channel mask: %X",
                CHANNEL_MASK_FROM_AUDIO_CONFIGURATION(m_StreamConfig.audioConfiguration));

    // Start with all codecs and profiles in priority order
    m_SupportedVideoFormats.append(VIDEO_FORMAT_AV1_HIGH10_444);
    m_SupportedVideoFormats.append(VIDEO_FORMAT_AV1_MAIN10);
    m_SupportedVideoFormats.append(VIDEO_FORMAT_H265_REXT10_444);
    m_SupportedVideoFormats.append(VIDEO_FORMAT_H265_MAIN10);
    m_SupportedVideoFormats.append(VIDEO_FORMAT_AV1_HIGH8_444);
    m_SupportedVideoFormats.append(VIDEO_FORMAT_AV1_MAIN8);
    m_SupportedVideoFormats.append(VIDEO_FORMAT_H265_REXT8_444);
    m_SupportedVideoFormats.append(VIDEO_FORMAT_H265);
    m_SupportedVideoFormats.append(VIDEO_FORMAT_H264_HIGH8_444);
    m_SupportedVideoFormats.append(VIDEO_FORMAT_H264);

    // PyroWave is only used when chosen explicitly; VCC_AUTO never picks it.
    // Without the runtime the saved choice behaves like Automatic (the
    // settings page hides it). With the runtime, a failed preflight stops the
    // launch with its reason instead of connecting.
    if (m_Preferences->videoCodecConfig == StreamingPreferences::VCC_FORCE_PYROWAVE) {
        const PyrowaveRuntime& pyrowaveRuntime = PyrowaveRuntime::get();
        if (!pyrowaveRuntime.isAvailable()) {
            const QString reason = pyrowaveRuntime.diagnosticMessage();
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "PyroWave unavailable, using Automatic: %s",
                        qUtf8Printable(reason));
        } else {
            PyrowavePreflightRequest request;
            request.window = testWindow;
            request.width = m_StreamConfig.width;
            request.height = m_StreamConfig.height;
            request.frameRate = m_StreamConfig.fps;
            const int hdrMode = static_cast<int>(m_Preferences->hdrMode);
            request.hdrMode = m_Preferences->enableHdr ? hdrMode : 0;

            const PyrowavePreflightResult preflight = PyrowaveVideoDecoder::preflight(request);
            if (!preflight.ok) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "PyroWave preflight failed: %s",
                             qUtf8Printable(preflight.reason));
                emit displayLaunchError(PyrowaveVideoDecoder::launchErrorText(preflight.reason));
                SDL_DestroyWindow(testWindow);
                SDL_QuitSubSystem(SDL_INIT_VIDEO);
                return false;
            }

            m_PyrowaveRequested = true;
        }
    }

    // YUV 4:4:4 is locked off while PyroWave is selected, for its fallback too.
    const bool enableYUV444 = m_Preferences->enableYUV444 && !m_PyrowaveRequested;
    prioritizeVideoFormats(m_SupportedVideoFormats, m_Preferences->videoCodecConfig, testWindow,
                           m_Preferences->enableHdr, enableYUV444, m_StreamConfig.width,
                           m_StreamConfig.height, m_StreamConfig.fps, m_Computer->gfeVersion);
    if (m_Preferences->enableHdr) {
        m_StreamConfig.hdrMode = static_cast<int>(m_Preferences->hdrMode);
    }

    switch (m_Preferences->windowMode)
    {
    default:
        // Normally we'd default to fullscreen desktop when starting in windowed
        // mode, but in the case of a slow GPU, we want to use real fullscreen
        // to allow the display to assist with the video scaling work.
        if (WMUtils::isGpuSlow()) {
            m_FullScreenFlag = SDL_WINDOW_FULLSCREEN;
            break;
        }
        // Fall-through
    case StreamingPreferences::WM_FULLSCREEN_DESKTOP:
        // Only use full-screen desktop mode if we're running a desktop environment
        if (WMUtils::isRunningDesktopEnvironment()) {
            m_FullScreenFlag = SDL_WINDOW_FULLSCREEN_DESKTOP;
            break;
        }
        // Fall-through
    case StreamingPreferences::WM_FULLSCREEN:
#ifdef Q_OS_DARWIN
        if (qEnvironmentVariableIntValue("I_WANT_BUGGY_FULLSCREEN") == 0) {
            // Don't use "real" fullscreen on macOS by default. See comments above.
            m_FullScreenFlag = SDL_WINDOW_FULLSCREEN_DESKTOP;
        }
        else {
            m_FullScreenFlag = SDL_WINDOW_FULLSCREEN;
        }
#else
        m_FullScreenFlag = SDL_WINDOW_FULLSCREEN;
#endif
        break;
    }

#if !SDL_VERSION_ATLEAST(2, 0, 11)
    // HACK: Using a full-screen window breaks mouse capture on the Pi's LXDE
    // GUI environment. Force the session to use windowed mode (which won't
    // really matter anyway because the MMAL renderer always draws full-screen).
    if (qgetenv("DESKTOP_SESSION") == "LXDE-pi") {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Forcing windowed mode on LXDE-Pi");
        m_FullScreenFlag = 0;
    }
#endif

    // Check for validation errors/warnings and emit
    // signals for them, if appropriate
    bool ret = validateLaunch(testWindow);

    if (ret) {
        // Video format is now locked in
        m_StreamConfig.supportedVideoFormats = m_SupportedVideoFormats.front();
        if (m_PyrowaveRequested) {
            m_StreamConfig.supportedVideoFormats =
                PyrowaveVideoDecoder::advertisedVideoFormats(m_StreamConfig.supportedVideoFormats);
        }

        // Populate decoder-dependent properties.
        // Must be done after validateLaunch() since m_StreamConfig is finalized.
        ret = populateDecoderProperties(testWindow);
    }

    SDL_DestroyWindow(testWindow);

    if (!ret) {
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        return false;
    }

    return true;
}

void Session::emitLaunchWarning(QString text)
{
    if (m_Preferences->configurationWarnings) {
        // Queue this launch warning to be displayed after validation
        m_LaunchWarnings.append(text);
        emit launchWarningsChanged();
    }
}

bool Session::validateLaunch(SDL_Window* testWindow)
{
    if (!m_Computer->isSupportedServerVersion) {
        emit displayLaunchError(tr("The version of GeForce Experience on %1 is not supported by this build of Moonlight. You must update Moonlight to stream from %1.").arg(m_Computer->name));
        return false;
    }

    if (m_Preferences->absoluteMouseMode && !m_App.isAppCollectorGame) {
        emitLaunchWarning(tr("Your selection to enable remote desktop mouse mode may cause problems in games."));
    }

    if (m_Preferences->videoDecoderSelection == StreamingPreferences::VDS_FORCE_SOFTWARE) {
        emitLaunchWarning(tr("Your settings selection to force software decoding may cause poor streaming performance."));
    }

    if (m_SupportedVideoFormats & VIDEO_FORMAT_MASK_AV1) {
        if (m_SupportedVideoFormats.maskByServerCodecModes(m_Computer->serverCodecModeSupport & SCM_MASK_AV1) == 0) {
            if (m_Preferences->videoCodecConfig == StreamingPreferences::VCC_FORCE_AV1) {
                emitLaunchWarning(tr("Your host software or GPU doesn't support encoding AV1."));
            }

            // Moonlight-common-c will handle this case already, but we want
            // to set this explicitly here so we can do our hardware acceleration
            // check below.
        }
        else {
            if (!m_Preferences->enableHdr && // HDR is checked below
                 m_Preferences->videoDecoderSelection == StreamingPreferences::VDS_AUTO && // Force hardware decoding checked below
                 m_Preferences->videoCodecConfig != StreamingPreferences::VCC_AUTO && // Auto VCC is already checked in initialize()
                 getDecoderAvailability(testWindow,
                                        m_Preferences->videoDecoderSelection,
                                        VIDEO_FORMAT_AV1_MAIN8,
                                        m_StreamConfig.width,
                                        m_StreamConfig.height,
                                        m_StreamConfig.fps) != DecoderAvailability::Hardware) {
                emitLaunchWarning(tr("Using software decoding due to your selection to force AV1 without GPU support. This may cause poor streaming performance."));
            }
        }
    }

    if (m_SupportedVideoFormats & VIDEO_FORMAT_MASK_H265) {
        if (m_Computer->maxLumaPixelsHEVC == 0) {
            if (m_Preferences->videoCodecConfig == StreamingPreferences::VCC_FORCE_HEVC) {
                emitLaunchWarning(tr("Your host PC doesn't support encoding HEVC."));
            }

            // Moonlight-common-c will handle this case already, but we want
            // to set this explicitly here so we can do our hardware acceleration
            // check below.
        }
        else {
            if (!m_Preferences->enableHdr && // HDR is checked below
                 m_Preferences->videoDecoderSelection == StreamingPreferences::VDS_AUTO && // Force hardware decoding checked below
                 m_Preferences->videoCodecConfig != StreamingPreferences::VCC_AUTO && // Auto VCC is already checked in initialize()
                 getDecoderAvailability(testWindow,
                                        m_Preferences->videoDecoderSelection,
                                        VIDEO_FORMAT_H265,
                                        m_StreamConfig.width,
                                        m_StreamConfig.height,
                                        m_StreamConfig.fps) != DecoderAvailability::Hardware) {
                emitLaunchWarning(tr("Using software decoding due to your selection to force HEVC without GPU support. This may cause poor streaming performance."));
            }

            if (m_Preferences->videoCodecConfig == StreamingPreferences::VCC_FORCE_HEVC) {
                m_SupportedVideoFormats.removeByMask(~VIDEO_FORMAT_MASK_H265);
            }
        }
    }

    applyVideoFormatServerRestrictions(m_SupportedVideoFormats, m_Computer->serverCodecModeSupport,
                                       m_Computer->maxLumaPixelsHEVC,
                                       m_Preferences->videoCodecConfig);

    if (!(m_SupportedVideoFormats & ~VIDEO_FORMAT_MASK_H264) &&
            m_Preferences->videoDecoderSelection == StreamingPreferences::VDS_AUTO &&
            getDecoderAvailability(testWindow,
                                   m_Preferences->videoDecoderSelection,
                                   VIDEO_FORMAT_H264,
                                   m_StreamConfig.width,
                                   m_StreamConfig.height,
                                   m_StreamConfig.fps) != DecoderAvailability::Hardware) {

        if (m_Preferences->videoCodecConfig == StreamingPreferences::VCC_FORCE_H264) {
            emitLaunchWarning(tr("Using software decoding due to your selection to force H.264 without GPU support. This may cause poor streaming performance."));
        }
        else {
            if (m_Computer->maxLumaPixelsHEVC == 0 &&
                    getDecoderAvailability(testWindow,
                                           m_Preferences->videoDecoderSelection,
                                           VIDEO_FORMAT_H265,
                                           m_StreamConfig.width,
                                           m_StreamConfig.height,
                                           m_StreamConfig.fps) == DecoderAvailability::Hardware) {
                emitLaunchWarning(tr("Your host PC and client PC don't support the same video codecs. This may cause poor streaming performance."));
            }
            else {
                emitLaunchWarning(tr("Your client GPU doesn't support H.264 decoding. This may cause poor streaming performance."));
            }
        }
    }

    // PyroWave negotiates HDR itself. Its fallback quietly loses the 10-bit
    // formats the host can't encode; the warnings below would be about a
    // codec that may never be used.
    if (m_Preferences->enableHdr && m_PyrowaveRequested) {
        m_SupportedVideoFormats.removeByMask(
            VIDEO_FORMAT_MASK_10BIT &
            ~m_SupportedVideoFormats.maskByServerCodecModes(m_Computer->serverCodecModeSupport));
    } else if (m_Preferences->enableHdr) {
        if (m_Preferences->videoCodecConfig == StreamingPreferences::VCC_FORCE_H264) {
            emitLaunchWarning(tr("HDR is not supported using the H.264 codec."));
            m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_10BIT);
        }
        else if (!(m_SupportedVideoFormats & VIDEO_FORMAT_MASK_10BIT)) {
            emitLaunchWarning(tr("This PC's GPU doesn't support 10-bit HEVC or AV1 decoding for HDR streaming."));
        }
        // Check that the server GPU supports HDR
        else if (m_SupportedVideoFormats.maskByServerCodecModes(m_Computer->serverCodecModeSupport & SCM_MASK_10BIT) == 0) {
            emitLaunchWarning(tr("Your host PC doesn't support HDR streaming."));
            m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_10BIT);
        }
        else if (m_Preferences->videoCodecConfig != StreamingPreferences::VCC_AUTO) { // Auto was already checked during init
            bool displayedHdrSoftwareDecodeWarning = false;

            // Check that the available HDR-capable codecs on the client and server are compatible
            if (m_SupportedVideoFormats.maskByServerCodecModes(m_Computer->serverCodecModeSupport & SCM_AV1_MAIN10)) {
                auto da = getDecoderAvailability(testWindow,
                                                 m_Preferences->videoDecoderSelection,
                                                 VIDEO_FORMAT_AV1_MAIN10,
                                                 m_StreamConfig.width,
                                                 m_StreamConfig.height,
                                                 m_StreamConfig.fps);
                if (da == DecoderAvailability::None) {
                    emitLaunchWarning(tr("This PC's GPU doesn't support AV1 Main10 decoding for HDR streaming."));
                    m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_AV1_MAIN10);
                }
                else if (da == DecoderAvailability::Software &&
                           m_Preferences->videoDecoderSelection != StreamingPreferences::VDS_FORCE_SOFTWARE &&
                           !displayedHdrSoftwareDecodeWarning) {
                    emitLaunchWarning(tr("Using software decoding due to your selection to force HDR without GPU support. This may cause poor streaming performance."));
                    displayedHdrSoftwareDecodeWarning = true;
                }
            }
            if (m_SupportedVideoFormats.maskByServerCodecModes(m_Computer->serverCodecModeSupport & SCM_HEVC_MAIN10)) {
                auto da = getDecoderAvailability(testWindow,
                                                 m_Preferences->videoDecoderSelection,
                                                 VIDEO_FORMAT_H265_MAIN10,
                                                 m_StreamConfig.width,
                                                 m_StreamConfig.height,
                                                 m_StreamConfig.fps);
                if (da == DecoderAvailability::None) {
                    emitLaunchWarning(tr("This PC's GPU doesn't support HEVC Main10 decoding for HDR streaming."));
                    m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_H265_MAIN10);
                }
                else if (da == DecoderAvailability::Software &&
                         m_Preferences->videoDecoderSelection != StreamingPreferences::VDS_FORCE_SOFTWARE &&
                         !displayedHdrSoftwareDecodeWarning) {
                    emitLaunchWarning(tr("Using software decoding due to your selection to force HDR without GPU support. This may cause poor streaming performance."));
                    displayedHdrSoftwareDecodeWarning = true;
                }
            }
        }

        // Check for compatibility between server and client codecs
        if ((m_SupportedVideoFormats & VIDEO_FORMAT_MASK_10BIT) && // Ignore this check if we already failed one above
            !(m_SupportedVideoFormats.maskByServerCodecModes(m_Computer->serverCodecModeSupport) & VIDEO_FORMAT_MASK_10BIT)) {
            emitLaunchWarning(tr("Your host PC and client PC don't support the same HDR video codecs."));
            m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_10BIT);
        }
    }

    // YUV 4:4:4 is locked off while PyroWave is selected.
    if (m_Preferences->enableYUV444 && !m_PyrowaveRequested) {
        if (!(m_Computer->serverCodecModeSupport & SCM_MASK_YUV444)) {
            emitLaunchWarning(tr("Your host PC doesn't support YUV 4:4:4 streaming."));
            m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_YUV444);
        }
        else {
            m_SupportedVideoFormats.removeByMask(~m_SupportedVideoFormats.maskByServerCodecModes(m_Computer->serverCodecModeSupport));

            if (!m_SupportedVideoFormats.isEmpty() &&
                !(m_SupportedVideoFormats.front() & VIDEO_FORMAT_MASK_YUV444)) {
                emitLaunchWarning(tr("Your host PC doesn't support YUV 4:4:4 streaming for selected video codec."));
            }
            else if (m_Preferences->videoDecoderSelection != StreamingPreferences::VDS_FORCE_SOFTWARE) {
                while (!m_SupportedVideoFormats.isEmpty() &&
                       (m_SupportedVideoFormats.front() & VIDEO_FORMAT_MASK_YUV444) &&
                       getDecoderAvailability(testWindow,
                                              m_Preferences->videoDecoderSelection,
                                              m_SupportedVideoFormats.front(),
                                              m_StreamConfig.width,
                                              m_StreamConfig.height,
                                              m_StreamConfig.fps) != DecoderAvailability::Hardware) {
                    if (m_Preferences->videoDecoderSelection == StreamingPreferences::VDS_FORCE_HARDWARE) {
                        m_SupportedVideoFormats.removeFirst();
                    }
                    else {
                        emitLaunchWarning(tr("Using software decoding due to your selection to force YUV 4:4:4 without GPU support. This may cause poor streaming performance."));
                        break;
                    }
                }
                if (!m_SupportedVideoFormats.isEmpty() &&
                    !(m_SupportedVideoFormats.front() & VIDEO_FORMAT_MASK_YUV444)) {
                    emitLaunchWarning(tr("This PC's GPU doesn't support YUV 4:4:4 decoding for selected video codec."));
                }
            }
        }
    }

    if (m_StreamConfig.width >= 3840) {
        // Only allow 4K on GFE 3.x+
        if (m_Computer->gfeVersion.isEmpty() || m_Computer->gfeVersion.startsWith("2.")) {
            emitLaunchWarning(tr("GeForce Experience 3.0 or higher is required for 4K streaming."));

            m_StreamConfig.width = 1920;
            m_StreamConfig.height = 1080;
        }
    }

    // Test if audio works at the specified audio configuration
    bool audioTestPassed = testAudio(m_StreamConfig.audioConfiguration);

    // Gracefully degrade to stereo if surround sound doesn't work
    if (!audioTestPassed && CHANNEL_COUNT_FROM_AUDIO_CONFIGURATION(m_StreamConfig.audioConfiguration) > 2) {
        audioTestPassed = testAudio(AUDIO_CONFIGURATION_STEREO);
        if (audioTestPassed) {
            m_StreamConfig.audioConfiguration = AUDIO_CONFIGURATION_STEREO;
            emitLaunchWarning(tr("Your selected surround sound setting is not supported by the current audio device."));
        }
    }

    // If nothing worked, warn the user that audio will not work
    if (!audioTestPassed) {
        emitLaunchWarning(tr("Failed to open audio device. Audio will be unavailable during this session."));
    }

    // Check for unmapped gamepads
    if (!SdlInputHandler::getUnmappedGamepads().isEmpty()) {
        emitLaunchWarning(tr("An attached gamepad has no mapping and won't be usable. Visit the Moonlight help to resolve this."));
    }

    // If we removed all codecs with the checks above, use H.264 as the codec of last resort.
    if (m_SupportedVideoFormats.empty()) {
        m_SupportedVideoFormats.append(VIDEO_FORMAT_H264);
    }

    // NVENC will fail to initialize when any dimension exceeds 4096 using:
    // - H.264 on all versions of NVENC
    // - HEVC prior to Pascal
    //
    // However, if we aren't using Nvidia hosting software, don't assume anything about
    // encoding capabilities by using HEVC Main 10 support. It will likely be wrong.
    if ((m_StreamConfig.width > 4096 || m_StreamConfig.height > 4096) && m_Computer->isNvidiaServerSoftware) {
        // Pascal added support for 8K HEVC encoding support. Maxwell 2 could encode HEVC but only up to 4K.
        // We can't directly identify Pascal, but we can look for HEVC Main10 which was added in the same generation.
        if (m_Computer->maxLumaPixelsHEVC == 0 || !(m_Computer->serverCodecModeSupport & SCM_HEVC_MAIN10)) {
            emit displayLaunchError(tr("Your host PC's GPU doesn't support streaming video resolutions over 4K."));
            return false;
        }
        else if ((m_SupportedVideoFormats & ~VIDEO_FORMAT_MASK_H264) == 0) {
            emit displayLaunchError(tr("Video resolutions over 4K are not supported by the H.264 codec."));
            return false;
        }
    }

    if (m_Preferences->videoDecoderSelection == StreamingPreferences::VDS_FORCE_HARDWARE &&
            !(m_SupportedVideoFormats & VIDEO_FORMAT_MASK_10BIT) && // HDR was already checked for hardware decode support above
            getDecoderAvailability(testWindow,
                                   m_Preferences->videoDecoderSelection,
                                   m_SupportedVideoFormats.front(),
                                   m_StreamConfig.width,
                                   m_StreamConfig.height,
                                   m_StreamConfig.fps) != DecoderAvailability::Hardware) {
        if (m_Preferences->videoCodecConfig == StreamingPreferences::VCC_AUTO) {
            emit displayLaunchError(tr("Your selection to force hardware decoding cannot be satisfied due to missing hardware decoding support on this PC's GPU."));
        }
        else {
            emit displayLaunchError(tr("Your codec selection and force hardware decoding setting are not compatible. This PC's GPU lacks support for decoding your chosen codec."));
        }

        // Fail the launch, because we won't manage to get a decoder for the actual stream
        return false;
    }

#ifdef HAVE_PHYSICAL_DS5_HAPTICS
    if (m_Preferences->dualSenseHapticsMode == StreamingPreferences::DSHM_PHYSICAL) {
        if (!DualSenseHapticsRenderer::isAvailable()) {
            emitLaunchWarning(tr(
                "Physical DualSense haptics was selected, but no active USB DualSense four-channel "
                "audio endpoint was found yet. Moonlight will keep checking during this stream."));
        }
    }
#endif

    return true;
}


class DeferredSessionCleanupTask : public QRunnable
{
public:
    DeferredSessionCleanupTask(Session* session) :
        m_Session(session) {}

private:
    virtual ~DeferredSessionCleanupTask() override
    {
        // Allow another session to start now that we're cleaned up
        Session::s_ActiveSession = nullptr;
        Session::s_ActiveSessionSemaphore.release();

        // Notify that the session is ready to be cleaned up
        emit m_Session->readyForDeletion();
    }

    void run() override
    {
        // Only quit the running app if our session terminated gracefully
        bool shouldQuit =
                !m_Session->m_UnexpectedTermination &&
                m_Session->m_Preferences->quitAppAfter;

        // Notify the UI
        if (shouldQuit) {
            emit m_Session->quitStarting();
        }
        else {
            emit m_Session->sessionFinished(m_Session->m_PortTestResults);
        }

        // The video decoder must already be destroyed, since it could
        // try to interact with APIs that can only be called between
        // LiStartConnection() and LiStopConnection().
        SDL_assert(m_Session->m_VideoDecoder == nullptr);

        // Finish cleanup of the connection state
        QMetaObject::invokeMethod(m_Session, &Session::stopMicrophone, Qt::BlockingQueuedConnection);
        if (m_Session->m_DualSenseHapticsRenderer != nullptr) {
            m_Session->m_DualSenseHapticsRenderer->setControllerTarget(-1);
        }
        LiStopConnection();
        stopControllerRumbleAtConnectionBoundary(nullptr);
        delete m_Session->m_DualSenseHapticsRenderer;
        m_Session->m_DualSenseHapticsRenderer = nullptr;

        // Perform a best-effort app quit
        if (shouldQuit) {
            NvHTTP http(m_Session->m_Computer);

            // Logging is already done inside NvHTTP
            try {
                http.quitApp();
            } catch (const GfeHttpResponseException&) {
            } catch (const QtNetworkReplyException&) {
            }

            // Session is finished now
            emit m_Session->sessionFinished(m_Session->m_PortTestResults);
        }

        // Exit the entire program if requested
        if (m_Session->m_ShouldExit) {
            QCoreApplication::instance()->quit();
        }
    }

    Session* m_Session;
};

// Windowed sessions open at this height so the window does not cover the whole
// desktop on hosts whose stream resolution fits the screen.
static constexpr int kWindowedTargetHeight = 720;

void Session::getWindowDimensions(int& x, int& y,
                                  int& width, int& height)
{
    int displayIndex = 0;

    if (m_Window != nullptr) {
        displayIndex = SDL_GetWindowDisplayIndex(m_Window);
        SDL_assert(displayIndex >= 0);
    }
    // Create our window on the same display that Qt's UI
    // was being displayed on.
    else {
        Q_ASSERT(m_QtWindow != nullptr);
        if (m_QtWindow != nullptr) {
            QScreen* screen = m_QtWindow->screen();
            if (screen != nullptr) {
#ifdef Q_OS_WIN32
                QRect displayRect;
                const bool hasNativeDisplayRect =
                        qtWindowNativeMonitorBounds(m_QtWindow, displayRect);
                if (!hasNativeDisplayRect) {
                    displayRect = screen->geometry();
                }
#else
                QRect displayRect = screen->geometry();
#endif

                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Qt UI screen is at (%d,%d) %dx%d",
                            displayRect.x(), displayRect.y(),
                            displayRect.width(), displayRect.height());
                for (int i = 0; i < SDL_GetNumVideoDisplays(); i++) {
                    SDL_Rect displayBounds;

                    if (SDL_GetDisplayBounds(i, &displayBounds) == 0) {
#ifdef Q_OS_WIN32
                        const bool matchesDisplay = hasNativeDisplayRect
                                ? (displayBounds.x == displayRect.x() &&
                                   displayBounds.y == displayRect.y() &&
                                   displayBounds.w == displayRect.width() &&
                                   displayBounds.h == displayRect.height())
                                : (displayBounds.x == displayRect.x() &&
                                   displayBounds.y == displayRect.y());
#else
                        const bool matchesDisplay =
                                displayBounds.x == displayRect.x() &&
                                displayBounds.y == displayRect.y();
#endif
                        if (matchesDisplay) {
                            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                        "SDL found matching display %d",
                                        i);
                            displayIndex = i;
                            break;
                        }
                    }
                    else {
                        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                    "SDL_GetDisplayBounds(%d) failed: %s",
                                    i, SDL_GetError());
                    }
                }
            }
            else {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "Qt window is not associated with a QScreen!");
            }
        }
    }

    SDL_Rect usableBounds;
    if (SDL_GetDisplayUsableBounds(displayIndex, &usableBounds) == 0) {
        int desiredWidth = m_StreamConfig.width;
        int desiredHeight = m_StreamConfig.height;

        // Windowed sessions open at roughly 720p instead of the full stream
        // resolution. Starting at the stream size makes the window cover the
        // whole desktop whenever the host resolution fits the usable area,
        // which reads as full screen and makes the window hard to grab.
        if (m_Preferences->windowMode == StreamingPreferences::WM_WINDOWED &&
            desiredHeight > kWindowedTargetHeight) {
            desiredWidth =
                ((int)((float)desiredWidth * kWindowedTargetHeight / desiredHeight)) & ~0x1;
            desiredHeight = kWindowedTargetHeight & ~0x1;
        }

        // If the requested size fits within the usable display area, use it directly
        if (desiredWidth <= usableBounds.w && desiredHeight <= usableBounds.h) {
            width = desiredWidth;
            height = desiredHeight;
        } else {
            // Otherwise, use 80% of usable bounds and preserve aspect ratio
            SDL_Rect src, dst;
            src.x = src.y = dst.x = dst.y = 0;
            src.w = desiredWidth;
            src.h = desiredHeight;

            dst.w = ((int)(usableBounds.w * 0.80f)) & ~0x1;  // even width
            dst.h = ((int)(usableBounds.h * 0.80f)) & ~0x1;  // even height

            StreamUtils::scaleSourceToDestinationSurface(&src, &dst);

            width = dst.w;
            height = dst.h;
        }
    }
    else {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "SDL_GetDisplayUsableBounds() failed: %s",
                     SDL_GetError());

        width = m_StreamConfig.width;
        height = m_StreamConfig.height;
    }

    x = y = SDL_WINDOWPOS_CENTERED_DISPLAY(displayIndex);
}

void Session::updateOptimalWindowDisplayMode()
{
    // Qt owns output selection and shell state for an imported Wayland
    // surface. SDL cannot observe wl_surface output enter/leave events for a
    // surface owned by another toolkit, and modes are compositor-managed.
    if (m_WaylandStreamWindow != nullptr) {
        return;
    }

    SDL_DisplayMode desktopMode, bestMode, mode;
    int displayIndex = SDL_GetWindowDisplayIndex(m_Window);

    // Try the current display mode first. On macOS, this will be the normal
    // scaled desktop resolution setting.
    if (SDL_GetDesktopDisplayMode(displayIndex, &desktopMode) == 0) {
        // If this doesn't fit the selected resolution, use the native
        // resolution of the panel (unscaled).
        if (desktopMode.w < m_ActiveVideoWidth || desktopMode.h < m_ActiveVideoHeight) {
            SDL_Rect safeArea;
            if (!StreamUtils::getNativeDesktopMode(displayIndex, &desktopMode, &safeArea)) {
                return;
            }
        }
    }
    else {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "SDL_GetDesktopDisplayMode() failed: %s",
                    SDL_GetError());
        return;
    }

    // On devices with slow GPUs, we will try to match the display mode
    // to the video stream to offload the scaling work to the display.
    //
    // We also try to match the video resolution if we're using KMSDRM,
    // because scaling on the display is generally higher quality than
    // scaling performed by drmModeSetPlane().
    bool matchVideo;
    if (!Utils::getEnvironmentVariableOverride("MATCH_DISPLAY_MODE_TO_VIDEO", &matchVideo)) {
        matchVideo = WMUtils::isGpuSlow() || QString(SDL_GetCurrentVideoDriver()) == "KMSDRM";
    }

    bestMode = desktopMode;
    bestMode.refresh_rate = 0;
    if (!matchVideo) {
        // Start with the native desktop resolution and try to find
        // the highest refresh rate that our stream FPS evenly divides
        // (or simply the highest one in VRR mode).
        int numDisplayModes = SDL_GetNumDisplayModes(displayIndex);
        for (int i = 0; i < numDisplayModes; i++) {
            if (SDL_GetDisplayMode(displayIndex, i, &mode) == 0) {
                if (mode.w == desktopMode.w && mode.h == desktopMode.h &&
                    VrrPolicy::displayModeSuitsStream(mode.refresh_rate, m_StreamConfig.fps,
                                                      m_Preferences->enableVrr)) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "Found display mode with desktop resolution: %dx%dx%d",
                                mode.w, mode.h, mode.refresh_rate);
                    if (mode.refresh_rate > bestMode.refresh_rate) {
                        bestMode = mode;
                    }
                }
            }
        }
    }

    // If we didn't find a mode that matched the current resolution and
    // had a high enough refresh rate, start looking for lower resolution
    // modes that can meet the required refresh rate and minimum video
    // resolution. We will also try to pick a display mode that matches
    // aspect ratio closest to the video stream.
    if (bestMode.refresh_rate == 0) {
        float bestModeAspectRatio = 0;
        float videoAspectRatio = (float)m_ActiveVideoWidth / (float)m_ActiveVideoHeight;
        int numDisplayModes = SDL_GetNumDisplayModes(displayIndex);
        for (int i = 0; i < numDisplayModes; i++) {
            if (SDL_GetDisplayMode(displayIndex, i, &mode) == 0) {
                float modeAspectRatio = (float)mode.w / (float)mode.h;
                if (mode.w >= m_ActiveVideoWidth && mode.h >= m_ActiveVideoHeight &&
                    VrrPolicy::displayModeSuitsStream(mode.refresh_rate, m_StreamConfig.fps,
                                                      m_Preferences->enableVrr)) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "Found display mode with video resolution: %dx%dx%d",
                                mode.w, mode.h, mode.refresh_rate);
                    if (mode.refresh_rate >= bestMode.refresh_rate &&
                            (bestModeAspectRatio == 0 || fabs(videoAspectRatio - modeAspectRatio) <= fabs(videoAspectRatio - bestModeAspectRatio))) {
                        bestMode = mode;
                        bestModeAspectRatio = modeAspectRatio;
                    }
                }
            }
        }
    }

    if (bestMode.refresh_rate == 0) {
        // We may find no match if the user has moved a 120 FPS
        // stream onto a 60 Hz monitor (since no refresh rate can
        // divide our FPS setting). We'll stick to the default in
        // this case.
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "No matching display mode found; using desktop mode");
        bestMode = desktopMode;
    }

    if ((SDL_GetWindowFlags(m_Window) & SDL_WINDOW_FULLSCREEN_DESKTOP) == SDL_WINDOW_FULLSCREEN) {
        // Only print when the window is actually in full-screen exclusive mode,
        // otherwise we're not actually using the mode we've set here
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Chosen best display mode: %dx%dx%d",
                    bestMode.w, bestMode.h, bestMode.refresh_rate);
    }

    SDL_SetWindowDisplayMode(m_Window, &bestMode);
}

// Mirrors Foundation Sunshine's compute_aligned_resolution() for display reports.
static int hostEncodedDimension(int displayDimension, float scale)
{
    return qMax(64, (static_cast<int>(displayDimension * scale) + 1) & ~1);
}

static bool queueDecoderReset()
{
    SDL_Event resetEvent = {};
    resetEvent.type = SDL_RENDER_DEVICE_RESET;
    return SDL_PushEvent(&resetEvent) > 0;
}

// Replaces the video decoder in place, for callers that cannot wait for the
// SDL_RENDER_DEVICE_RESET path in exec() to run (tryReconnect() blocks that loop).
// Only the decoder is rebuilt: the window, V-Sync/VRR policy in effect and the
// input hooks all stay as they are, because nothing about the window changed.
bool Session::rebuildDecoderForReconnect()
{
    if (m_Window == nullptr) {
        return false;
    }

    const int displayHz = StreamUtils::getDisplayRefreshRate(m_Window);
    const bool tryNonaryVrr =
        m_Preferences->vrrImplementation == StreamingPreferences::VRR_IMPL_NONARY;
    const VrrPolicy::SyncDecision sync = VrrPolicy::decide(
        { m_Preferences->enableVsync, m_Preferences->framePacing, m_Preferences->enableVrr,
          m_StreamConfig.fps, displayHz, tryNonaryVrr });
    const bool smoothVrr =
        VrrPolicy::smoothEnabled(sync.enableVrr, m_Preferences->vrrSmooth, tryNonaryVrr);

    m_VrrPresentCapFps = !sync.enableVrr ? -1 : sync.nonaryVrr ? 0 : sync.presentCapFps;

    // Hold the decoder lock across the swap so drSubmitDecodeUnit() cannot pick up
    // the old decoder midway through. It trylocks and returns DR_OK when it cannot,
    // so this cannot deadlock against the decode thread.
    SDL_LockMutex(m_DecoderLock);

    delete m_VideoDecoder;
    m_VideoDecoder = nullptr;

    // The old decoder may have queued a reset of its own (device loss or an internal
    // error); drop it so it cannot tear down the decoder we are about to build.
    SDL_PumpEvents();
    SDL_FlushEvent(SDL_RENDER_DEVICE_RESET);

    if (!chooseDecoder(m_Preferences->videoDecoderSelection, m_Preferences->rendererSelection,
                       m_Window, m_ActiveVideoFormat, m_ActiveVideoWidth, m_ActiveVideoHeight,
                       m_ActiveVideoFrameRate, sync.enableVsync, sync.enableVrr,
                       sync.enableFramePacing, m_Preferences->videoEnhancement,
                       m_Preferences->ignoreAspectRatio, false, m_VideoDecoder,
                       sync.nonaryVrr ? StreamingPreferences::VRR_IMPL_NONARY
                                      : StreamingPreferences::VRR_IMPL_FORK,
                       m_Preferences->vrrLatencyMode, displayHz, smoothVrr)) {
        SDL_UnlockMutex(m_DecoderLock);
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Failed to rebuild decoder for reconnect");
        return false;
    }

    SDL_UnlockMutex(m_DecoderLock);

    if (m_InputHandler != nullptr) {
        m_InputHandler->setWindow(m_Window);
        m_InputHandler->setStreamDimensions(m_ActiveVideoWidth, m_ActiveVideoHeight);
        m_InputHandler->updatePointerRegionLock();
    }

    m_VideoDecoder->setHdrMode(LiGetCurrentHostDisplayHdrMode());

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "Rebuilt decoder for reconnect: %dx%d@%d",
                m_ActiveVideoWidth, m_ActiveVideoHeight, m_ActiveVideoFrameRate);
    return true;
}

void Session::restoreResolutionMatchOverride()
{
    m_ResolutionMatch.explicitOverride = m_HasExplicitStreamQualityOverride;
}

void Session::scheduleWindowResolutionMatch()
{
    constexpr Uint32 RESOLUTION_MATCH_DEBOUNCE_MS = 400;

    // Restarted by every resize event, so only the settled size is requested
    if ((m_Preferences->resolutionMatchWindow || m_ResolutionMatch.oneShot) &&
        m_ResolutionMatch.hostSupported && !m_ResolutionMatch.explicitOverride) {
        if (m_LiveResolutionTransaction.isActive()) {
            m_ResolutionMatch.deferred = true;
            return;
        }
        m_ResolutionMatch.deferred = false;
        m_ResolutionMatch.deadline = SDL_GetTicks() + RESOLUTION_MATCH_DEBOUNCE_MS;
    }
}

void Session::scheduleInitialWindowResolutionMatch(bool awaitingFullscreenEntry)
{
    // Window creation does not emit SIZE_CHANGED on every platform. Match the
    // initial size only after fullscreen entry is settled or has failed.
    if (!awaitingFullscreenEntry && !isStreamingWindowFullscreen()) {
        scheduleWindowResolutionMatch();
    }
}

bool Session::requestWindowResolutionMatchNow()
{
    const Uint32 now = SDL_GetTicks();
    if (!m_ResolutionMatch.hostSupported || m_SuppressConnectionErrorDialog ||
        m_PendingStreamQuality || m_PendingStreamConfiguration ||
        m_LiveResolutionTransaction.isActive() || m_ResolutionMatch.oneShot ||
        (m_ResolutionMatch.requestTicks != 0 &&
         !SDL_TICKS_PASSED(now, m_ResolutionMatch.requestTicks + 5000)) ||
        (m_ResolutionMatch.lastAttemptTicks != 0 &&
         !SDL_TICKS_PASSED(now, m_ResolutionMatch.lastAttemptTicks + 400))) {
        return false;
    }
    m_ResolutionMatch.explicitOverride = false;
    m_ResolutionMatch.oneShot = true;
    scheduleWindowResolutionMatch();
    return true;
}

void Session::processWindowResolutionMatch()
{
    if (m_ResolutionMatch.decoderResetPending && queueDecoderReset()) {
        m_ResolutionMatch.decoderResetPending = false;
    }

    if ((!m_Preferences->resolutionMatchWindow && !m_ResolutionMatch.oneShot) ||
        !m_ResolutionMatch.hostSupported) {
        m_ResolutionMatch.deadline = 0;
        m_ResolutionMatch.oneShot = false;
        return;
    }
    if (m_ResolutionMatch.explicitOverride && !m_ResolutionMatch.oneShot) {
        m_ResolutionMatch.deadline = 0;
        return;
    }
    if (m_ResolutionMatch.deferred && !m_LiveResolutionTransaction.isActive() &&
        !m_PendingStreamQuality && !m_PendingStreamConfiguration &&
        !m_SuppressConnectionErrorDialog) {
        m_ResolutionMatch.deferred = false;
        scheduleWindowResolutionMatch();
    }
    if (m_PendingStreamQuality || m_PendingStreamConfiguration ||
        m_LiveResolutionTransaction.isActive() || m_SuppressConnectionErrorDialog) {
        return;
    }

    // A host display mode change can take a few seconds, and the host doesn't
    // answer requests it ignores.
    constexpr Uint32 RESOLUTION_REQUEST_TIMEOUT_MS = 5000;
    constexpr int MIN_REQUESTED_DIMENSION = 256;
    constexpr int MAX_REQUESTED_DIMENSION = 16384;

    const Uint32 now = SDL_GetTicks();
    if (m_ResolutionMatch.deadline == 0 || !SDL_TICKS_PASSED(now, m_ResolutionMatch.deadline)) {
        return;
    }

    // Let the host answer the previous request first, so the window is compared
    // against the resolution the host actually ended up with.
    if (m_ResolutionMatch.requestTicks != 0 &&
        !SDL_TICKS_PASSED(now, m_ResolutionMatch.requestTicks + RESOLUTION_REQUEST_TIMEOUT_MS)) {
        m_ResolutionMatch.deadline = now + 100;
        return;
    }

    m_ResolutionMatch.deadline = 0;
    m_ResolutionMatch.requestTicks = 0;
    m_ResolutionMatch.deferred = false;

    int width, height;
    if (isStreamingWindowFullscreen()) {
        // Fullscreen goes back to the resolution the stream was started with
        width = m_StreamConfig.width;
        height = m_StreamConfig.height;
    } else if (isStreamingWindowMinimized()) {
        m_ResolutionMatch.deferred = true;
        return;
    } else {
#if SDL_VERSION_ATLEAST(2, 26, 0)
        SDL_GetWindowSizeInPixels(m_Window, &width, &height);
#else
        SDL_GL_GetDrawableSize(m_Window, &width, &height);
#endif
    }

    // Encoders require even dimensions. The host ignores sizes outside its
    // supported range without answering, so don't ask for them.
    const QSize target(width & ~1, height & ~1);
    if (target.width() < MIN_REQUESTED_DIMENSION || target.height() < MIN_REQUESTED_DIMENSION ||
        target.width() > MAX_REQUESTED_DIMENSION || target.height() > MAX_REQUESTED_DIMENSION) {
        m_ResolutionMatch.oneShot = false;
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Window size is outside host resolution limits");
        return;
    }

    // Neither the current size nor a repeat of a request the host ignored would change anything
    const QSize stream(m_ActiveVideoWidth, m_ActiveVideoHeight);
    if (target == stream || target == m_ResolutionMatch.requestedSize) {
        m_ResolutionMatch.oneShot = false;
        return;
    }

    const StreamQuality::LiveResolutionState liveState{ m_ResolutionMatch.hostSupported &&
                                                            m_ResolutionMatch.streamsDisplay1To1,
                                                        m_ResolutionMatch.hostDisplaySize, stream,
                                                        false };
    if (!StreamQuality::canApplyLiveResolution(target, liveState)) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Live resolution isn't eligible; not requesting %dx%d yet", target.width(),
                    target.height());
        m_ResolutionMatch.deferred = true;
        return;
    }

    const bool wasOneShot = m_ResolutionMatch.oneShot;
    m_ResolutionMatch.oneShot = false;
    m_ResolutionMatch.lastAttemptTicks = now;
    if (!m_LiveResolutionTransaction.begin(
            m_ConnectionGeneration.load(), stream, target, now,
            wasOneShot ? StreamQuality::LiveResolutionTransaction::ExplicitTimeoutMs
                       : StreamQuality::LiveResolutionTransaction::WindowMatchTimeoutMs,
            false)) {
        m_ResolutionMatch.deferred = true;
        return;
    }
    const int result = LiSendResolutionChangeRequest(target.width(), target.height());
    if (result == LI_RESOLUTION_CHANGE_OK) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Requested %dx%d stream resolution to match the window", target.width(),
                    target.height());
        m_ResolutionMatch.requestedSize = target;
        m_ResolutionMatch.requestTicks = now;
    } else {
        m_LiveResolutionTransaction.cancel();
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "LiSendResolutionChangeRequest(%d, %d) failed: %d", target.width(),
                    target.height(), result);
        if (result == LI_RESOLUTION_CHANGE_ERR_UNSUPPORTED) {
            m_ResolutionMatch.hostSupported = false;
        }
    }
}

void Session::handleHostResolutionReport(int width, int height, Uint32 generation)
{
    if (generation != m_ConnectionGeneration.load() || width <= 0 || height <= 0) {
        return;
    }

    // Display reports are not encoded dimensions. Keep the stream-start scale,
    // swapping its axes when the display orientation changes, just as the host does.
    const QSize reported(width, height);
    const bool transactionForConnection = m_LiveResolutionTransaction.isActive() &&
                                          m_LiveResolutionTransaction.generation() == generation;
    const QSize previousDisplay = m_ResolutionMatch.hostDisplaySize;
    if (!previousDisplay.isValid()) {
        const int streamWidth = m_StreamConfig.width;
        const int streamHeight = m_StreamConfig.height;
        const bool orientationMismatch = (height > width) == (streamWidth > streamHeight);
        m_ResolutionMatch.hostScaleX =
            static_cast<float>(streamWidth) / (orientationMismatch ? height : width);
        m_ResolutionMatch.hostScaleY =
            static_cast<float>(streamHeight) / (orientationMismatch ? width : height);
        m_ResolutionMatch.streamsDisplay1To1 = StreamQuality::hostStreamingDisplayIsOneToOne(
            reported, QSize(streamWidth, streamHeight));
    } else if (reported != previousDisplay && reported == previousDisplay.transposed()) {
        std::swap(m_ResolutionMatch.hostScaleX, m_ResolutionMatch.hostScaleY);
    }
    if (transactionForConnection) {
        m_LiveResolutionTransaction.observeHostReport(generation, previousDisplay, reported,
                                                      SDL_GetTicks());
    }
    m_ResolutionMatch.hostDisplaySize = reported;
    m_ResolutionMatch.requestTicks = 0;

    // Retry a match that was skipped while the host couldn't apply it
    if (m_ResolutionMatch.deferred) {
        scheduleWindowResolutionMatch();
    }

    const int encodedWidth = hostEncodedDimension(width, m_ResolutionMatch.hostScaleX);
    const int encodedHeight = hostEncodedDimension(height, m_ResolutionMatch.hostScaleY);
    if (encodedWidth == m_ActiveVideoWidth && encodedHeight == m_ActiveVideoHeight) {
        return;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Host changed the stream resolution to %dx%d; recreating the decoder", encodedWidth,
                encodedHeight);

    // Destroy the old decoder now so it never receives frames at the new
    // resolution. drSubmitDecodeUnit() drops frames until the reset creates
    // the new decoder and requests an IDR frame.
    SDL_LockMutex(m_DecoderLock);
    delete m_VideoDecoder;
    m_VideoDecoder = nullptr;
    m_ActiveVideoWidth = encodedWidth;
    m_ActiveVideoHeight = encodedHeight;
    SDL_UnlockMutex(m_DecoderLock);

    m_ResolutionMatch.requestedSize = QSize();
    m_ResolutionMatch.decoderResetPending = !queueDecoderReset();
    if (m_ResolutionMatch.decoderResetPending) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Failed to queue decoder reset for resolution change, will retry: %s",
                    SDL_GetError());
    }
    updateStreamQualityMenuState();
}

void Session::processLiveResolutionTransaction()
{
    if (!m_LiveResolutionTransaction.isActive()) {
        return;
    }

    const bool explicitRequest = m_LiveResolutionTransaction.isExplicit();
    const QSize target = m_LiveResolutionTransaction.target();
    const QSize current = m_LiveResolutionTransaction.current();
    const StreamQuality::Settings targetSettings = m_LiveResolutionTargetSettings;
    if (!m_LiveResolutionTransaction.expire(SDL_GetTicks())) {
        return;
    }

    m_LiveResolutionAwaitingFirstFrame = false;
    m_ResolutionMatch.requestTicks = 0;
    if (!explicitRequest) {
        return;
    }

    m_ResolutionMatch.requestedSize = QSize();
    m_HasFailedLiveResolution = true;
    m_FailedLiveResolution = targetSettings;
    m_FailedLiveResolutionCurrent = current;
    m_StreamQualityResultMessage = tr("Host did not apply %1; retry Live or choose Reconnect")
                                       .arg(StreamQuality::resolutionName(target));
    showStreamingToast(m_StreamQualityResultMessage, 5000);
    updateStreamQualityMenuState();
}

void Session::handleLiveResolutionFirstFrame(Uint32 generation)
{
    if (!m_LiveResolutionTransaction.isActive() ||
        generation != m_LiveResolutionTransaction.generation()) {
        return;
    }

    const bool explicitRequest = m_LiveResolutionTransaction.isExplicit();
    const QSize target = m_LiveResolutionTransaction.target();
    const QSize observed = m_LiveResolutionTransaction.observedSize();
    const StreamQuality::Settings targetSettings = m_LiveResolutionTargetSettings;
    const StreamQuality::LiveResolutionResult result =
        m_LiveResolutionTransaction.firstFrame(generation);
    if (result == StreamQuality::LiveResolutionResult::Waiting) {
        return;
    }

    m_LiveResolutionAwaitingFirstFrame = false;
    m_ResolutionMatch.requestedSize = QSize();
    m_ResolutionMatch.requestTicks = 0;
    m_ResolutionMatch.deadline = 0;

    const QSize accepted = observed.isValid() ? observed : target;
    const int fps = m_ActiveVideoFrameRate > 0 ? m_ActiveVideoFrameRate : m_StreamConfig.fps;
    if (explicitRequest) {
        m_StreamConfig.width = accepted.width();
        m_StreamConfig.height = accepted.height();
        m_StreamQualityOverride = StreamQuality::Settings{ accepted.width(), accepted.height(), fps,
                                                           m_StreamConfig.bitrate };
        m_HasExplicitStreamQualityOverride = true;
    }

    if (explicitRequest && result == StreamQuality::LiveResolutionResult::Applied) {
        m_HasFailedLiveResolution = false;
        m_FailedLiveResolutionCurrent = QSize();
        m_StreamQualityResultMessage =
            tr("Live resolution applied: %1").arg(StreamQuality::resolutionName(accepted));
        if (targetSettings.bitrateKbps > 0 &&
            targetSettings.bitrateKbps != m_StreamConfig.bitrate) {
            requestRuntimeBitrateChange(targetSettings.bitrateKbps);
        }
        showStreamingToast(m_StreamQualityResultMessage, 3500);
    } else if (explicitRequest) {
        m_HasFailedLiveResolution = true;
        m_FailedLiveResolution = targetSettings;
        m_FailedLiveResolutionCurrent = accepted;
        m_FailedLiveResolution.width = target.width();
        m_FailedLiveResolution.height = target.height();
        m_StreamQualityResultMessage =
            tr("Host applied %1 instead of requested %2; retry Live or choose Reconnect")
                .arg(StreamQuality::resolutionName(accepted),
                     StreamQuality::resolutionName(target));
        showStreamingToast(m_StreamQualityResultMessage, 5000);
    } else {
        m_HasFailedLiveResolution = false;
        m_FailedLiveResolutionCurrent = QSize();
        m_StreamQualityResultMessage.clear();
    }

    updateStreamQualityMenuState();
}

void Session::retryFailedLiveResolution(bool reconnect)
{
    if (!m_HasFailedLiveResolution || m_LiveResolutionTransaction.isActive() ||
        m_SuppressConnectionErrorDialog) {
        return;
    }

    OverlayMenuPanel::StreamQualityRequest request;
    request.resolution = QSize(m_FailedLiveResolution.width, m_FailedLiveResolution.height);
    request.fps = m_FailedLiveResolution.fps;
    request.forceReconnect = reconnect;
    request.forceLive = !reconnect;
    m_HasFailedLiveResolution = false;
    m_FailedLiveResolutionCurrent = QSize();
    m_StreamQualityResultMessage.clear();
    requestStreamQualityChange(request);
}

Session::WindowMode Session::streamingWindowMode() const
{
    if (m_WaylandStreamWindow != nullptr) {
        return isStreamingWindowFullscreen() ? WindowMode::Borderless : WindowMode::Windowed;
    }
    if (m_Window != nullptr) {
        const Uint32 flags = SDL_GetWindowFlags(m_Window);
        if ((flags & SDL_WINDOW_FULLSCREEN_DESKTOP) == SDL_WINDOW_FULLSCREEN_DESKTOP) {
            return WindowMode::Borderless;
        }
        if (flags & SDL_WINDOW_FULLSCREEN) {
            return WindowMode::Fullscreen;
        }
        if (isStreamingWindowBorderlessOnDisplay()) {
            return WindowMode::Borderless;
        }
    }
    return WindowMode::Windowed;
}

bool Session::supportsStreamingWindowMode(WindowMode mode) const
{
    if (m_Window == nullptr)
        return false;
#if !SDL_VERSION_ATLEAST(2, 0, 11)
    if (qgetenv("DESKTOP_SESSION") == "LXDE-pi") {
        return mode == WindowMode::Windowed;
    }
#endif
    if (mode == WindowMode::Fullscreen) {
        if (m_WaylandStreamWindow != nullptr || strcmp(SDL_GetCurrentVideoDriver(), "wayland") == 0)
            return false;
#ifdef Q_OS_DARWIN
        return qEnvironmentVariableIntValue("I_WANT_BUGGY_FULLSCREEN") != 0;
#endif
    }
    if (mode != WindowMode::Fullscreen && !WMUtils::isRunningDesktopEnvironment()) {
        return false;
    }
    return true;
}

bool Session::setStreamingWindowMode(WindowMode mode)
{
    const WindowMode previous = streamingWindowMode();
    if (m_Window != nullptr && previous == mode)
        return true;
    if (!supportsStreamingWindowMode(mode)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Requested live window mode is not supported");
        showStreamingToast(tr("This window mode is not supported on this platform."), 3500);
        return false;
    }

    if (previous == WindowMode::Windowed) {
        if (m_WaylandStreamWindow != nullptr) {
            m_WindowedBounds = m_WaylandStreamWindow->geometry();
            m_WindowedMaximized =
                m_WaylandStreamWindow->windowStates().testFlag(Qt::WindowMaximized);
        } else {
            int x, y, width, height;
            SDL_GetWindowPosition(m_Window, &x, &y);
            SDL_GetWindowSize(m_Window, &width, &height);
            m_WindowedBounds = QRect(x, y, width, height);
            m_WindowedMaximized = (SDL_GetWindowFlags(m_Window) & SDL_WINDOW_MAXIMIZED) != 0;
        }
    }

    bool decoderDestroyed = false;
    bool accepted = true;
#if defined(Q_OS_WIN32) || defined(Q_OS_DARWIN)
    // Destroy the video decoder before toggling full-screen because D3D9 can try
    // to put the window back into full-screen before we've managed to destroy
    // the renderer. This leads to excessive flickering and can cause the window
    // decorations to get messed up as SDL and D3D9 fight over the window style.
    //
    // On Apple Silicon Macs, the AVSampleBufferDisplayLayer may cause WindowServer
    // to deadlock when transitioning out of fullscreen. Destroy the decoder before
    // exiting fullscreen as a workaround. See issue #973.
    SDL_LockMutex(m_DecoderLock);
    delete m_VideoDecoder;
    m_VideoDecoder = nullptr;
    SDL_UnlockMutex(m_DecoderLock);
    decoderDestroyed = true;
#endif

    // Qt owns the native Wayland toplevel, so only Qt may change its shell
    // state. SDL continues to own window state everywhere else.
    if (m_WaylandStreamWindow != nullptr) {
        if (mode != WindowMode::Windowed) {
            m_WaylandStreamWindow->showFullScreen();
        } else {
            m_WaylandStreamWindow->showNormal();
            if (m_WindowedBounds.isValid())
                m_WaylandStreamWindow->setGeometry(m_WindowedBounds);
            if (m_WindowedMaximized)
                m_WaylandStreamWindow->showMaximized();
        }
        processQtOverlayEvents();
    } else {
        const Uint32 flags = mode == WindowMode::Windowed     ? 0
                             : mode == WindowMode::Borderless ? SDL_WINDOW_FULLSCREEN_DESKTOP
                                                              : SDL_WINDOW_FULLSCREEN;
        if (SDL_SetWindowFullscreen(m_Window, flags) < 0) {
            accepted = false;
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Live SDL_SetWindowFullscreen() failed: %s",
                        SDL_GetError());
            showStreamingToast(
                tr("Could not change window mode: %1").arg(QString::fromUtf8(SDL_GetError())),
                4500);
        } else if (mode == WindowMode::Windowed) {
            // Explicit remembered bounds also avoid SDL's macOS exclusive-exit
            // giant-window bug; fullscreen-to-fullscreen never overwrites them.
            SDL_SetWindowBordered(m_Window, SDL_TRUE);
            if (m_WindowedBounds.isValid()) {
                SDL_SetWindowSize(m_Window, m_WindowedBounds.width(), m_WindowedBounds.height());
                SDL_SetWindowPosition(m_Window, m_WindowedBounds.x(), m_WindowedBounds.y());
            }
            if (m_WindowedMaximized)
                SDL_MaximizeWindow(m_Window);
        }
    }

    // A failed/no-size-change SDL transition still needs to recreate a decoder
    // destroyed by the platform workaround, not wait for a future resize.
    if (decoderDestroyed) {
        SDL_Event event = {};
        event.type = SDL_RENDER_DEVICE_RESET;
        pushEventOrWarn(event);
    }

    const bool changed = streamingWindowMode() == mode;
    if (changed && mode != WindowMode::Windowed) {
        m_FullScreenFlag =
            mode == WindowMode::Borderless ? SDL_WINDOW_FULLSCREEN_DESKTOP : SDL_WINDOW_FULLSCREEN;
    }
    if (!changed && m_WaylandStreamWindow != nullptr) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Qt did not enter the requested live window mode");
        showStreamingToast(tr("The window system did not accept the requested window mode."), 3500);
    }

    // Input handler might need to start/stop keyboard grab after changing modes
    m_InputHandler->updateKeyboardGrabState();

    // Input handler might need stop/stop mouse grab after changing modes
    m_InputHandler->updatePointerRegionLock();
    syncQtOverlayWindowsWithSdlWindowState();
    updateWindowModeMenuState();
    return accepted && changed;
}

void Session::toggleFullscreen()
{
    WindowMode target = WindowMode::Windowed;
    if (streamingWindowMode() == WindowMode::Windowed) {
        target = m_FullScreenFlag == SDL_WINDOW_FULLSCREEN ? WindowMode::Fullscreen
                                                           : WindowMode::Borderless;
        if (!supportsStreamingWindowMode(target)) {
            target = supportsStreamingWindowMode(WindowMode::Borderless) ? WindowMode::Borderless
                                                                         : WindowMode::Fullscreen;
        }
    }
    setStreamingWindowMode(target);
}

void Session::updateWindowModeMenuState()
{
    if (m_MenuPanel != nullptr) {
        m_MenuPanel->updateWindowModeState(streamingWindowMode(),
                                           supportsStreamingWindowMode(WindowMode::Windowed),
                                           supportsStreamingWindowMode(WindowMode::Borderless),
                                           supportsStreamingWindowMode(WindowMode::Fullscreen));
    }
}

bool Session::handleWindowModeMenuAction(OverlayMenuPanel::MenuAction action)
{
    const auto mode = OverlayMenuPanel::windowModeForAction(action);
    if (!mode)
        return false;
    m_DeferCaptureRestore = true;
    setStreamingWindowMode(*mode);
    restoreCaptureAfterWindowModeChange();
    return true;
}

void Session::restoreCaptureAfterWindowModeChange()
{
    if (!m_DeferCaptureRestore)
        return;
    m_DeferCaptureRestore = false;
    if (m_WasCapturedBeforeMenu) {
        SDL_Delay(100);
        SDL_FlushEvent(SDL_MOUSEMOTION);
        if (isStreamingWindowVisible())
            m_InputHandler->setCaptureActive(true);
        m_WasCapturedBeforeMenu = false;
    }
}

bool Session::isStreamingWindowFullscreen() const
{
    if (m_WaylandStreamWindow != nullptr) {
        return m_WaylandStreamWindow->windowStates().testFlag(Qt::WindowFullScreen);
    }
    return m_Window != nullptr && (SDL_GetWindowFlags(m_Window) & SDL_WINDOW_FULLSCREEN) != 0;
}

bool Session::usesQtWaylandStreamWindow() const
{
    return m_WaylandStreamWindow != nullptr;
}

bool Session::isStreamingWindowBorderlessOnDisplay() const
{
    if (isStreamingWindowMinimized()) {
        return false;
    }
    if (m_WaylandStreamWindow != nullptr) {
        QScreen* screen = m_WaylandStreamWindow->screen();
        return screen != nullptr && (m_WaylandStreamWindow->flags() & Qt::FramelessWindowHint) &&
               m_WaylandStreamWindow->geometry().contains(screen->geometry());
    }
    if (m_Window == nullptr || !(SDL_GetWindowFlags(m_Window) & SDL_WINDOW_BORDERLESS)) {
        return false;
    }
    const int display = SDL_GetWindowDisplayIndex(m_Window);
    SDL_Rect bounds;
    if (display < 0 || SDL_GetDisplayBounds(display, &bounds) < 0) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Cannot determine borderless system-key capture bounds: %s", SDL_GetError());
        return false;
    }
    int x, y, width, height;
    SDL_GetWindowPosition(m_Window, &x, &y);
    SDL_GetWindowSize(m_Window, &width, &height);
    return QRect(x, y, width, height).contains(QRect(bounds.x, bounds.y, bounds.w, bounds.h));
}

void Session::minimizeStreamingWindow()
{
    if (m_WaylandStreamWindow != nullptr) {
        m_WaylandStreamWindow->showMinimized();
        processQtOverlayEvents();
    } else if (m_Window != nullptr) {
        SDL_MinimizeWindow(m_Window);
    }
}

// ---- Qt-based overlay menu methods ----

QRect Session::qtOverlayParentGeometry() const
{
    if (m_WaylandStreamWindow != nullptr) {
        return QRect(QPoint(), m_WaylandStreamWindow->size());
    }
    return qtOverlayGeometryForSdlWindow(m_Window);
}

QPoint Session::qtOverlayPositionForSdlPoint(int x, int y) const
{
    const QRect parentRect = qtOverlayParentGeometry();
    if (!parentRect.isValid() || m_Window == nullptr) {
        return QCursor::pos();
    }

    return QPoint(parentRect.x() + x, parentRect.y() + y);
}

#ifdef HAS_QT_SDL_WAYLAND_BRIDGE
void Session::syncWaylandSdlWindowState()
{
    if (m_WaylandStreamWindow == nullptr || m_Window == nullptr) {
        return;
    }

    const QSize logicalSize = m_WaylandStreamWindow->size();
    const qreal scale = m_WaylandStreamWindow->devicePixelRatio();
    const WaylandWindowMetrics::Size calculatedPixelSize =
        WaylandWindowMetrics::pixelSize({ logicalSize.width(), logicalSize.height() }, scale);
    const QSize pixelSize(calculatedPixelSize.width, calculatedPixelSize.height);

    int sdlWidth = 0;
    int sdlHeight = 0;
    SDL_GetWindowSize(m_Window, &sdlWidth, &sdlHeight);
    if (pixelSize != QSize(sdlWidth, sdlHeight)) {
        // The imported Qt surface owns scaling. SDL is deliberately not marked
        // high-DPI-aware, so its external-surface size is expressed in pixels.
        SDL_SetWindowSize(m_Window, pixelSize.width(), pixelSize.height());
        SDL_GetWindowSize(m_Window, &sdlWidth, &sdlHeight);
    }

    // wl_pointer coordinates use Qt's logical surface size. SDL touch events
    // are normalized against the imported SDL window's physical extent, so
    // retain both sizes to reconstruct the Wayland surface coordinate.
    if (m_InputHandler != nullptr) {
        m_InputHandler->setWaylandWindowCoordinateMetrics(
            { { logicalSize.width(), logicalSize.height() }, { sdlWidth, sdlHeight } });
    }

    const Qt::WindowStates states = m_WaylandStreamWindow->windowStates();
    const bool visible = m_WaylandStreamWindow->isVisible() && !isStreamingWindowMinimized();
    QScreen* screen = m_WaylandStreamWindow->screen();
    const qreal refreshRate = screen != nullptr ? screen->refreshRate() : 0.0;
    const bool outputChanged =
        m_WaylandWindowSnapshot.valid &&
        (screen != m_WaylandWindowSnapshot.screen ||
         !qFuzzyCompare(scale + 1.0, m_WaylandWindowSnapshot.devicePixelRatio + 1.0) ||
         !qFuzzyCompare(refreshRate + 1.0, m_WaylandWindowSnapshot.refreshRate + 1.0));
    const bool qtStateChanged = logicalSize != m_WaylandWindowSnapshot.size ||
                                states != m_WaylandWindowSnapshot.states ||
                                visible != m_WaylandWindowSnapshot.visible || outputChanged;
    m_WaylandWindowSnapshot.size = logicalSize;
    m_WaylandWindowSnapshot.states = states;
    m_WaylandWindowSnapshot.visible = visible;
    m_WaylandWindowSnapshot.screen = screen;
    m_WaylandWindowSnapshot.devicePixelRatio = scale;
    m_WaylandWindowSnapshot.refreshRate = refreshRate;
    m_WaylandWindowSnapshot.valid = true;

    if (qtStateChanged) {
        syncQtOverlayWindowsWithSdlWindowState();
        updateWindowModeMenuState();
        if (m_InputHandler != nullptr) {
            m_InputHandler->refreshRemoteCursorScale();
            m_InputHandler->updateKeyboardGrabState();
            m_InputHandler->updatePointerRegionLock();
        }
    }

    if (outputChanged && m_VideoDecoder != nullptr) {
        SDL_Event resetEvent = {};
        resetEvent.type = SDL_RENDER_DEVICE_RESET;
        if (SDL_PushEvent(&resetEvent) < 0) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Failed to queue renderer reset for Wayland output change: %s",
                        SDL_GetError());
        }
    }
}
#endif

void Session::showQtOverlayMenu(std::optional<QPoint> pointerGlobalPosition)
{
    if (!m_MenuPanel || m_MenuPanel->isMenuVisible() || m_MenuPanel->isClosing()) return;
    if (!isStreamingWindowVisible()) return;

    // Wait for decoder initialization on Wayland.
    if (m_WaylandStreamWindow != nullptr && m_VideoDecoder == nullptr) {
        return;
    }

    // A detached menu remains reachable from its shortcut even without an
    // attached edge or button trigger.
    if (m_Preferences->overlayMenuPosition == StreamingPreferences::OMP_DISABLED &&
        !m_MenuDetached) {
        return; // Do not show
    }

    const QRect parentRect = overlayMenuBounds();
    if (!parentRect.isValid()) {
        return;
    }

    // Save capture state and release mouse. A hold to release the mouse ends
    // here: the menu now owns the pointer and restores capture when it closes.
    m_WasCapturedBeforeMenu =
        m_InputHandler->cancelMouseHoldRelease() || m_InputHandler->isCaptureActive();
    m_PendingDesktopMouseMode.reset();
    if (m_WasCapturedBeforeMenu) {
        m_InputHandler->setCaptureActive(false);
    }

    // Flush stale mouse motion events from relative mode
    SDL_FlushEvent(SDL_MOUSEMOTION);

    applyOverlayMenuOptionsToPanel();

    // Rebuild for the current gamepad set before applying dynamic menu state.
    GamepadUiStyle gamepadUiStyle = m_InputHandler->getGamepadUiStyle();
    m_MenuPanel->setGamepadHints(
        m_InputHandler->hasConnectedGamepads(), gamepadUiStyle, m_Preferences->swapFaceButtons,
        m_InputHandler->getGamepadQuitEnabled()
            ? gamepadQuitComboGlyphText(gamepadUiStyle, m_InputHandler->getGamepadQuitCombo(),
                                        m_Preferences->swapFaceButtons)
            : QString());

    if (m_Preferences->usbForwardingEnabled &&
        m_RemoteUsbState != OverlayMenuPanel::RemoteUsbState::Opening &&
        m_RemoteUsbState != OverlayMenuPanel::RemoteUsbState::Open &&
        m_RemoteUsbState != OverlayMenuPanel::RemoteUsbState::Stopping) {
        enumerateRemoteUsb();
    }

    // Update dynamic state before showing
    m_MenuPanel->updateMicrophoneState(m_MicStream != nullptr);
    m_MenuPanel->updateBitrateState(m_Preferences->bitrateKbps);
    updateStreamQualityMenuState();
    updateWindowModeMenuState();
    updateLiveMenuState();
    updateConnectionMenuInfo();
    m_MenuPanel->updateGamepadMouseState(m_InputHandler->isMouseEmulationActive());
    // The trigger position controls where the menu opens; a manually dragged
    // position is the only independent location override.
    m_MenuPanel->updateMenuPositionState(
        menuPlacementActionForPreference(m_Preferences->overlayMenuPosition));
    m_MenuPanel->updateMenuStyleState();
    m_MenuPanel->updateMenuAttachmentState(m_MenuDetached);
    if (m_StatsOverlay) {
        m_MenuPanel->updateStatsOverlayState(
            m_StatsOverlay->preset(), m_StatsOverlay->usesCompositorWindow(),
            m_StatsOverlay->isDetached(), m_StatsOverlay->opacityPercent());
    }
    updateFileMappingMenuState();
    updateFileTransferMenuState();
    updateRemoteUsbMenuState();
    updateHostActionsMenuState();

    if (m_MenuDetached) {
        m_MenuPanel->showWithPlacement(OverlayMenu::Placement::Dragged, parentRect.x(),
                                       parentRect.y(), parentRect.width(), parentRect.height(),
                                       std::nullopt, std::nullopt);
        if (m_MenuButton) {
            m_MenuButton->hideButton();
        }
        return;
    }

    // A manually dragged attached menu keeps its position; otherwise it follows its trigger.
    if (showQtOverlayMenuAtDraggedPosition(parentRect)) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "Qt overlay menu shown at its dragged position");
        return;
    }

    switch (m_Preferences->overlayMenuPosition) {
    case StreamingPreferences::OMP_LEFT_EDGE:
        m_MenuPanel->showAtLeftEdge(parentRect.x(), parentRect.y(), parentRect.width(),
                                    parentRect.height(), pointerGlobalPosition);
        break;
    case StreamingPreferences::OMP_TOP_EDGE:
        m_MenuPanel->showAtTopEdge(parentRect.x(), parentRect.y(), parentRect.width(),
                                   parentRect.height(), pointerGlobalPosition);
        break;
    case StreamingPreferences::OMP_BUTTON:
    {
        // Open next to the current button position, including after the user drags it.
        const QPoint menuPosition = pointerGlobalPosition.value_or(
                m_MenuButton ? m_MenuButton->geometry().center() : QCursor::pos());
        m_MenuPanel->showAtCursor(parentRect.x(), parentRect.y(), parentRect.width(),
                                  parentRect.height(), menuPosition);
        // Hide button while menu is visible
        if (m_MenuButton) {
            m_MenuButton->hideButton();
        }
        break;
    }
    case StreamingPreferences::OMP_RIGHT_EDGE:
    default:
        m_MenuPanel->showAtRightEdge(parentRect.x(), parentRect.y(), parentRect.width(),
                                     parentRect.height(), pointerGlobalPosition);
        break;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Qt overlay menu shown at (%d,%d) %dx%d",
                parentRect.x(), parentRect.y(), parentRect.width(), parentRect.height());
}

void Session::hideQtOverlayMenu()
{
    if (!m_MenuPanel || !m_MenuPanel->isMenuVisible()) return;
    m_MenuPanel->closeMenu();
    // Note: close callback handles mouse capture restore
}

void Session::toggleQtOverlayMenu()
{
    if (!m_MenuPanel) return;

    if (m_MenuPanel->isMenuVisible()) {
        hideQtOverlayMenu();
    } else {
        showQtOverlayMenu();
    }
}

bool Session::isStreamingWindowVisible() const
{
    if (m_WaylandStreamWindow != nullptr) {
        return m_WaylandStreamWindow->isVisible() && !isStreamingWindowMinimized();
    }

    if (m_Window == nullptr) {
        return false;
    }

    Uint32 windowFlags = SDL_GetWindowFlags(m_Window);
    return (windowFlags & SDL_WINDOW_SHOWN) &&
           !(windowFlags & (SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED));
}

bool Session::isStreamingWindowFocused() const
{
    if (m_WaylandStreamWindow != nullptr) {
        return m_WaylandStreamWindow->isActive();
    }

    return m_Window != nullptr && (SDL_GetWindowFlags(m_Window) & SDL_WINDOW_INPUT_FOCUS) != 0;
}

bool Session::isStreamingWindowMinimized() const
{
#ifdef HAS_QT_SDL_WAYLAND_BRIDGE
    if (m_WaylandStreamWindow != nullptr) {
        return WaylandQtSdlBridge::isStreamWindowMinimized(m_WaylandStreamWindow);
    }
#endif
    return m_Window != nullptr && (SDL_GetWindowFlags(m_Window) & SDL_WINDOW_MINIMIZED) != 0;
}

void Session::syncQtOverlayWindowsWithSdlWindowState()
{
    if (m_StatsOverlay) {
        m_StatsOverlay->syncWithStreamWindow(isStreamingWindowVisible());
    }

    // Detached menu and toast windows use WindowStaysOnTopHint so they can sit above
    // the SDL stream window. Hide them while another application owns input
    // focus; otherwise the button would remain visible above that application
    // even though the stream window itself is covered.
    if (!isStreamingWindowVisible() || !isStreamingWindowFocused()) {
        if (m_MenuPanel && m_MenuPanel->isMenuVisible()) {
            m_MenuPanel->closeMenu();
        }
#ifdef MOONLIGHT_ENABLE_FUNCTION_TESTS
        if (m_StylusReplayTest) {
            // This also cancels a deferred request that has not become visible yet.
            m_StylusReplayTest->closePanel();
        }
#endif
        if (m_MenuButton) {
            m_MenuButton->hideButton();
        }
        if (m_Toast) {
            m_Toast->dismissImmediately();
        }
        return;
    }

    if (!m_MenuButton) {
        return;
    }

    if (!m_OverlayMenuOptions.buttonEnabled ||
        (m_MenuPanel && (m_MenuPanel->isMenuVisible() || m_MenuPanel->isClosing()))) {
        m_MenuButton->hideButton();
        return;
    }

    const QRect parentRect = qtOverlayParentGeometry();
    if (parentRect.isValid()) {
        m_MenuButton->showButton(parentRect.x(), parentRect.y(),
                                 parentRect.width(), parentRect.height());
    }
}

void Session::updateAudioMuteState()
{
    m_AudioMuted = m_ManualAudioMuted || (m_Preferences->muteOnFocusLoss && !m_StreamInputFocused);
}

bool Session::handleOverlayMenuShortcutEvent(const SDL_KeyboardEvent& event)
{
    if (!m_MenuPanel || !m_MenuPanel->isCapturingShortcut()) {
        return false;
    }
    Qt::KeyboardModifiers modifiers = Qt::NoModifier;
    if (event.keysym.mod & KMOD_CTRL) {
        modifiers |= Qt::ControlModifier;
    }
    if (event.keysym.mod & KMOD_ALT) {
        modifiers |= Qt::AltModifier;
    }
    if (event.keysym.mod & KMOD_SHIFT) {
        modifiers |= Qt::ShiftModifier;
    }
    if (event.keysym.mod & KMOD_GUI) {
        modifiers |= Qt::MetaModifier;
    }
    m_MenuPanel->handleShortcutKey(event.keysym.scancode, modifiers, event.type == SDL_KEYDOWN);
    return true;
}

void Session::finishOverlayMenuInput()
{
    if (m_PendingDesktopMouseMode) {
        m_InputHandler->setAbsoluteMouseMode(*m_PendingDesktopMouseMode);
        m_PendingDesktopMouseMode.reset();
    }
    // The speed slider can be moved between sessions; apply it when the overlay
    // menu closes so the next mouse move already uses the new value.
    if (m_InputHandler != nullptr) {
        m_InputHandler->setMouseSpeedScale(m_Preferences->mouseSpeedScale);
    }
    if (m_WasCapturedBeforeMenu && !m_DeferCaptureRestore) {
        // The menu can close after the transfer window opened (File Transfer is
        // itself a menu row). Taking the pointer back here would leave the new
        // window visible and unclickable, so the transfer window wins while it
        // is up and hands the pointer back from its own close handler.
        const bool transferWindowUp = m_TransferWindow != nullptr && m_TransferWindow->isVisible();
        if (isStreamingWindowVisible() && !transferWindowUp) {
            m_InputHandler->setCaptureActive(true);
        }
        m_WasCapturedBeforeMenu = false;
    }
}

void Session::updateLiveMenuState()
{
    if (!m_MenuPanel || !m_InputHandler) {
        return;
    }
    m_MenuPanel->updateInputState(
        m_PendingDesktopMouseMode.value_or(m_InputHandler->isAbsoluteMouseMode()),
        m_WasCapturedBeforeMenu, m_InputHandler->isCapturedCursorVisible(),
        m_InputHandler->isPointerRegionLockEnabled(),
        m_InputHandler->isSystemKeyCaptureEnabledForWindow());
    m_MenuPanel->updateAudioState(m_ManualAudioMuted, m_Preferences->muteOnFocusLoss);
    const Uint32 now = SDL_GetTicks();
    const bool canMatch = !m_SuppressConnectionErrorDialog && !m_PendingStreamQuality &&
                          !m_PendingStreamConfiguration &&
                          !m_LiveResolutionTransaction.isActive() && !m_ResolutionMatch.oneShot &&
                          (m_ResolutionMatch.requestTicks == 0 ||
                           SDL_TICKS_PASSED(now, m_ResolutionMatch.requestTicks + 5000)) &&
                          (m_ResolutionMatch.lastAttemptTicks == 0 ||
                           SDL_TICKS_PASSED(now, m_ResolutionMatch.lastAttemptTicks + 400));
    m_MenuPanel->updateResolutionMatchState(
        m_ResolutionMatch.hostSupported, m_Preferences->resolutionMatchWindow,
        isStreamingWindowFullscreen(), canMatch,
        m_Preferences->resolutionMatchWindow && m_ResolutionMatch.explicitOverride);
}

bool Session::handleLiveMenuAction(OverlayMenuPanel::MenuAction action)
{
    using Action = OverlayMenuPanel::MenuAction;
    switch (action) {
    case Action::UngrabInput:
        m_WasCapturedBeforeMenu = false;
        m_InputHandler->setCaptureActive(false);
        m_InputHandler->raiseAllKeys();
        showStreamingToast(tr("Click the stream to recapture"), 3000);
        return true;
    case Action::SetMouseModeGame:
    case Action::SetMouseModeDesktop:
        m_PendingDesktopMouseMode = action == Action::SetMouseModeDesktop;
        break;
    case Action::ToggleAudioMute:
        m_ManualAudioMuted = !m_ManualAudioMuted;
        updateAudioMuteState();
        break;
    case Action::ToggleMuteOnFocusLoss:
        m_Preferences->muteOnFocusLoss = !m_Preferences->muteOnFocusLoss;
        m_Preferences->save();
        updateAudioMuteState();
        break;
    case Action::ToggleResolutionMatch:
        m_Preferences->resolutionMatchWindow = !m_Preferences->resolutionMatchWindow;
        m_Preferences->save();
        if (m_Preferences->resolutionMatchWindow) {
            m_ResolutionMatch.explicitOverride = false;
            m_HasExplicitStreamQualityOverride = false;
        }
        if (m_Preferences->resolutionMatchWindow) {
            scheduleWindowResolutionMatch();
        }
        break;
    case Action::MatchResolutionNow:
        m_ResolutionMatch.explicitOverride = false;
        m_HasExplicitStreamQualityOverride = false;
        if (requestWindowResolutionMatchNow()) {
            showStreamingToast(tr("Window-size request queued; host support is best-effort"), 3000);
        } else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Match now is not available");
            showStreamingToast(tr("Window-size request is not available right now"), 3000);
        }
        return true;
    case Action::RetryLiveResolution:
        retryFailedLiveResolution(false);
        return true;
    case Action::ReconnectStreamQuality:
        retryFailedLiveResolution(true);
        break;
    case Action::ToggleCursorHide:
    case Action::TogglePointerRegionLock:
        if (!m_PendingDesktopMouseMode.value_or(m_InputHandler->isAbsoluteMouseMode())) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "This control requires Desktop mouse mode");
            return true;
        }
        return false;
    default:
        return false;
    }
    updateLiveMenuState();
    return true;
}

void Session::dispatchQtMenuAction(OverlayMenuPanel::MenuAction action)
{
    if (handleLiveMenuAction(action)) {
        return;
    }
    if (const auto placement = menuPlacementForAction(action)) {
        // The original positions also bring back their own placement
        m_Preferences->setOverlayMenuPosition(*placement);
        m_Preferences->save();
        OverlayMenuSettings().resetDraggedPosition();
        reloadOverlayMenuOptions();
        return;
    }
    if (handleOverlayMenuOptionAction(action)) {
        return;
    }
    if (handleStatsOverlayMenuAction(action)) {
        return;
    }
    if (handleWindowModeMenuAction(action)) {
        return;
    }

    // Quick actions run through the same dispatcher as keyboard shortcuts
    const QString shortcutAction = OverlayMenuPanel::shortcutActionId(action);
    switch (action) {
    case OverlayMenuPanel::MenuAction::ToggleFullScreen:
        // Defer capture restore until after fullscreen toggle completes
        m_DeferCaptureRestore = true;
        break;

    case OverlayMenuPanel::MenuAction::OpenFileTransfer:
        showFileTransferWindow();
        return;

    case OverlayMenuPanel::MenuAction::ShowHostFiles:
        appendFileMappingDiagnostic(
                QStringLiteral("overlay.click_host_files"),
                QStringLiteral("state=%1 detail=%2 mount_path=%3")
                        .arg(fileMappingStateName(m_FileMappingState),
                             m_FileMappingDetail,
                             m_FileMappingMountPath),
                m_Computer ? m_Computer->uuid : QString(),
                m_FileMappingSessionId);
        if (m_FileMappingState == OverlayMenuPanel::FileMappingState::Checking ||
            m_FileMappingState == OverlayMenuPanel::FileMappingState::Unknown) {
            showStreamingToast(tr("Checking host file sharing..."), 2000);
        }
        else if (m_FileMappingState == OverlayMenuPanel::FileMappingState::Mounting) {
            showStreamingToast(tr("Preparing host files..."), 2000);
        }
        else if (m_FileMappingState == OverlayMenuPanel::FileMappingState::Open &&
                 !m_FileMappingMountPath.isEmpty()) {
            openFileMappingMountPath();
            showStreamingToast(tr("Opening host files..."), 2000);
        }
        else if (m_FileMappingState == OverlayMenuPanel::FileMappingState::Available) {
            startFileMappingMount();
        }
        else if (m_FileMappingState == OverlayMenuPanel::FileMappingState::Error ||
                 m_FileMappingState == OverlayMenuPanel::FileMappingState::Unavailable) {
            showStreamingToast(m_FileMappingToast.isEmpty()
                               ? tr("Host file sharing is not available. Retrying...")
                               : m_FileMappingToast + tr(" Retrying..."),
                               4500);
            startFileMappingUxProbe();
        }
        else {
            showStreamingToast(tr("Host file sharing is not available."), 3000);
        }
        return;

    // --- Microphone toggle ---
    // Deferred: toggle mic outside processEvents() to avoid QAudioSource heap corruption
    case OverlayMenuPanel::MenuAction::ToggleMicrophone:
        m_PendingMicToggle = true;
        return;

    // --- Gamepad mouse emulation toggle ---
    // Immediately activates/deactivates mouse emulation on the connected gamepad
    case OverlayMenuPanel::MenuAction::ToggleGamepadMouse:
    {
        if (m_InputHandler) {
            bool nowActive = m_InputHandler->toggleGamepadMouseEmulation();
            if (m_MenuPanel) {
                m_MenuPanel->updateGamepadMouseState(nowActive);
            }
        }
        return;
    }

    // --- Bitrate ---
    // Adjustments from the overlay menu (scrubber row + presets) arrive via
    // the panel's bitrate change callback; nothing to dispatch here.

#ifdef MOONLIGHT_ENABLE_FUNCTION_TESTS
    case OverlayMenuPanel::MenuAction::OpenStylusReplayPanel:
        // Developer-only integration boundary: transfer capture ownership,
        // then delegate all test UI and replay behavior to StylusReplayTest.
        m_WasCapturedBeforeStylusReplayPanel =
                m_WasCapturedBeforeStylusReplayPanel || m_WasCapturedBeforeMenu;
        m_WasCapturedBeforeMenu = false;
        if (m_StylusReplayTest) {
            const QRect parentRect = qtOverlayParentGeometry();
            if (parentRect.isValid()) {
                m_StylusReplayTest->requestShow(parentRect);
            }
            else {
                restoreCaptureAfterStylusReplayPanel();
            }
        }
        else {
            restoreCaptureAfterStylusReplayPanel();
        }
        return;
#endif

    default:
        if (shortcutAction.isEmpty()) {
            return;
        }
        break;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Qt overlay menu action: %d", (int)action);
    m_InputHandler->getShortcutDispatcher().trigger(shortcutAction);
    updateLiveMenuState();

    // Restore mouse capture after window-state-changing actions complete
    restoreCaptureAfterWindowModeChange();
}

#ifdef MOONLIGHT_ENABLE_FUNCTION_TESTS
void Session::restoreCaptureAfterStylusReplayPanel()
{
    if (!m_WasCapturedBeforeStylusReplayPanel) {
        return;
    }

    m_WasCapturedBeforeStylusReplayPanel = false;
    if (m_MenuPanel && (m_MenuPanel->isMenuVisible() || m_MenuPanel->isClosing())) {
        // Let the overlay menu restore capture when it closes instead of
        // recapturing input underneath a visible menu.
        m_WasCapturedBeforeMenu = true;
        return;
    }

    if (isStreamingWindowVisible()) {
        SDL_RaiseWindow(m_Window);
        SDL_FlushEvent(SDL_MOUSEMOTION);
        m_InputHandler->setCaptureActive(true);
    }
}

#endif

void Session::showFileTransferToast(const ClipboardIpc::TransferEvent& event)
{
    switch (event.state) {
    case ClipboardIpc::TransferState::Started:
        // A new file resets the rate samples; otherwise the first line of the
        // next transfer would report the previous one's speed.
        m_FileReceiveSampleMs = 0;
        m_FileReceiveSampleBytes = -1;
        m_FileReceiveToastTicks = 0;
        TaskbarProgress::begin(m_Window);
        showStreamingToast(tr("Receiving %1 from the host…").arg(event.name), 2500);
        break;
    case ClipboardIpc::TransferState::Progress: {
        if (event.size <= 0 || event.bytes < 0) {
            break;
        }
        const quint32 now = SDL_GetTicks();
        if (m_FileReceiveToastTicks != 0 && !SDL_TICKS_PASSED(now, m_FileReceiveToastTicks + 500)) {
            break;
        }
        m_FileReceiveToastTicks = now;

        // The helper reports bytes only, so the rate comes from comparing this
        // sample with the previous one. The first progress line has no previous
        // sample and shows no speed rather than a bogus one.
        const auto sizeText = [](qint64 bytes) {
            return QLocale().formattedDataSize(bytes, 1, QLocale::DataSizeTraditionalFormat);
        };
        // Kept to one short line: the taskbar bar already shows the proportion,
        // so the text only has to answer "how fast" and "how long left".
        QString line =
            tr("Receiving %1  %2%").arg(event.name).arg(int(event.bytes * 100 / event.size));
        // Rate and remaining time come from two samples; the first progress line
        // has none and shows the byte counts alone rather than an invented speed.
        const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
        if (m_FileReceiveSampleBytes >= 0 && nowMs > m_FileReceiveSampleMs) {
            const double seconds = (nowMs - m_FileReceiveSampleMs) / 1000.0;
            const double rate = (event.bytes - m_FileReceiveSampleBytes) / seconds;
            if (rate > 0) {
                line += QLatin1Char(' ') + tr("%1/s").arg(sizeText(qint64(rate)));
                const qint64 remaining = event.size - event.bytes;
                if (remaining > 0) {
                    const int etaSeconds = int(remaining / rate);
                    line +=
                        QLatin1Char(' ') +
                        (etaSeconds >= 60 ? tr("%1 min left").arg((etaSeconds + 59) / 60)
                                          : tr("%1 s left").arg(etaSeconds < 1 ? 1 : etaSeconds));
                }
            }
        }
        m_FileReceiveSampleMs = nowMs;
        m_FileReceiveSampleBytes = event.bytes;
        // The bar updates on every progress line, not on the toast's slower
        // throttle: it costs one call and is what makes the copy visible while
        // the window is behind something else.
        TaskbarProgress::update(m_Window, event.bytes, event.size);
        showStreamingToast(line, 1200);
        break;
    }
    case ClipboardIpc::TransferState::Finished:
        TaskbarProgress::end(m_Window);
        showStreamingToast(
            tr("Saved %1 to %2")
                .arg(event.name, QDir::toNativeSeparators(QFileInfo(event.path).absolutePath())),
            5000);
        break;
    case ClipboardIpc::TransferState::Failed:
        TaskbarProgress::end(m_Window);
        showStreamingToast(tr("Couldn't receive %1: %2").arg(event.name, event.error), 5000);
        break;
    }
}

void Session::showStreamingToast(const QString& message, int durationMs)
{
    if (!m_Toast) return;

    const QRect parentRect = qtOverlayParentGeometry();
    if (!parentRect.isValid()) {
        return;
    }
    m_Toast->showToast(parentRect.x(), parentRect.y(),
                       parentRect.width(), parentRect.height(),
                       message, durationMs);
}

void Session::processQtOverlayEvents()
{
#ifdef Q_OS_DARWIN
    if (m_MacQtEventPumpInputGuard) {
        m_MacQtEventPumpInputGuard->beginEventProcessing();
    }
#endif
    QCoreApplication::processEvents(QEventLoop::AllEvents);
#ifdef HAS_QT_SDL_WAYLAND_BRIDGE
    syncWaylandSdlWindowState();
#endif
#ifdef Q_OS_DARWIN
    if (m_MacQtEventPumpInputGuard) {
        m_MacQtEventPumpInputGuard->finishEventProcessing();
    }
#endif
}

class TransferRemoteListTask : public QRunnable
{
public:
    using Entry = TransferWindow::RemoteEntry;
    using Callback =
        std::function<void(bool ok, const QVector<Entry>& entries, const QString& error)>;

    TransferRemoteListTask(NvComputer computer, Callback callback)
        : m_Computer(std::move(computer)), m_Callback(std::move(callback))
    {
    }

    void run() override
    {
        auto client = std::make_shared<FileMappingProtocolAdapter>(m_Computer);
        const FileMapping::Capability capability = client->fetchCapability(3000);
        if (!capability.enabled) {
            m_Callback(false, QVector<Entry>(),
                       capability.error.ok() ? QObject::tr("Host is not sharing any folder")
                                             : capability.error.message);
            return;
        }
        const FileMapping::Error connectError = client->connectSession(capability, 5000);
        if (!connectError.ok()) {
            m_Callback(false, QVector<Entry>(), connectError.message);
            return;
        }

        auto vfs = std::make_shared<FileMapping::ProtocolRemoteVfs>(client, 5000);
        const FileMapping::ChildrenResult root = vfs->children(FileMapping::VfsItemId::root());
        if (!root.ok()) {
            m_Callback(false, QVector<Entry>(), root.error.message);
            return;
        }
        // The root level lists the host's shared mappings, not files. Descend
        // into the first one, which is the folder the user actually shared.
        QVector<Entry> entries;
        if (!root.items.isEmpty()) {
            const FileMapping::ChildrenResult inside = vfs->children(root.items.first().id);
            if (!inside.ok()) {
                m_Callback(false, QVector<Entry>(), inside.error.message);
                return;
            }
            for (const FileMapping::VfsItem& item : inside.items) {
                Entry entry;
                entry.name =
                    item.directory ? item.displayName + QLatin1Char('/') : item.displayName;
                entry.mappingId = item.mappingId;
                entry.remotePath = item.remotePath;
                entry.size = qint64(item.size);
                entry.directory = item.directory;
                entries.append(entry);
            }
        }
        m_Callback(true, entries, QString());
    }

private:
    NvComputer m_Computer;
    Callback m_Callback;
};

class TransferDownloadTask : public QRunnable
{
public:
    using ProgressCallback = std::function<void(qint64 written, qint64 total)>;
    using DoneCallback = std::function<void(bool ok, const QString& path, const QString& error)>;

    TransferDownloadTask(NvComputer computer, QString mappingId, QString remotePath,
                         QString localPath, qint64 size, ProgressCallback progress,
                         DoneCallback done)
        : m_Computer(std::move(computer)), m_MappingId(std::move(mappingId)),
          m_RemotePath(std::move(remotePath)), m_LocalPath(std::move(localPath)), m_Size(size),
          m_Progress(std::move(progress)), m_Done(std::move(done))
    {
    }

    // Pauses the copy between chunks. The socket lives on this worker thread,
    // so the flag is read here and written from the UI thread.
    void setPaused(bool paused) { m_Paused.store(paused); }

    // Cancelling has to survive a pause, so it is a second flag rather than a
    // third state: a cancelled task that is also paused must still exit.
    void setCancelled(bool cancelled) { m_Cancelled.store(cancelled); }

    void run() override
    {
        auto client = std::make_shared<FileMappingProtocolAdapter>(m_Computer);
        const FileMapping::Capability capability = client->fetchCapability(3000);
        if (!capability.enabled) {
            m_Done(false, QString(),
                   capability.error.ok() ? QObject::tr("Host is not sharing any folder")
                                         : capability.error.message);
            return;
        }
        const FileMapping::Error connectError = client->connectSession(capability, 5000);
        if (!connectError.ok()) {
            m_Done(false, QString(), connectError.message);
            return;
        }

        auto vfs = std::make_shared<FileMapping::ProtocolRemoteVfs>(client, 5000);
        const FileMapping::OpenResult opened =
            vfs->open(FileMapping::ProtocolRemoteVfs::nodeId(m_MappingId, m_RemotePath));
        if (!opened.ok()) {
            m_Done(false, QString(), opened.error.message);
            return;
        }

        QFile out(m_LocalPath + QStringLiteral(".part"));
        if (!out.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
            m_Done(false, QString(), out.errorString());
            return;
        }

        qint64 written = 0;
        constexpr quint32 kChunk = 256 * 1024;
        while (true) {
            while (m_Paused.load() && !m_Cancelled.load()) {
                QThread::msleep(50);
            }
            if (m_Cancelled.load()) {
                out.close();
                QFile::remove(out.fileName());
                m_Done(false, QString(), QObject::tr("Cancelled"));
                return;
            }
            const FileMapping::ReadResult chunk =
                vfs->read(opened.handle, quint64(written), kChunk);
            if (!chunk.ok()) {
                out.close();
                QFile::remove(out.fileName());
                m_Done(false, QString(), chunk.error.message);
                return;
            }
            if (chunk.data.isEmpty()) {
                break;
            }
            if (out.write(chunk.data) != chunk.data.size()) {
                const QString reason = out.errorString();
                out.close();
                QFile::remove(out.fileName());
                m_Done(false, QString(), reason);
                return;
            }
            written += chunk.data.size();
            if (m_Progress) {
                m_Progress(written, m_Size > 0 ? m_Size : written);
            }
        }
        vfs->close(opened.handle);
        out.close();

        if (m_Size > 0 && written != m_Size) {
            QFile::remove(out.fileName());
            m_Done(false, QString(),
                   QObject::tr("Host sent %1 of %2 bytes").arg(written).arg(m_Size));
            return;
        }
        // Never overwrite an existing file: the window is a viewer, not a mover.
        QString finalPath = m_LocalPath;
        int suffix = 1;
        while (QFileInfo::exists(finalPath)) {
            finalPath = QStringLiteral("%1 (%2)%3")
                            .arg(m_LocalPath.left(m_LocalPath.size() -
                                                  QFileInfo(m_LocalPath).suffix().size() - 1))
                            .arg(suffix++)
                            .arg(QLatin1Char('.') + QFileInfo(m_LocalPath).suffix());
        }
        if (!QFile::rename(out.fileName(), finalPath)) {
            QFile::remove(out.fileName());
            m_Done(false, QString(), QObject::tr("Cannot finish writing the file"));
            return;
        }
        m_Done(true, finalPath, QString());
    }

private:
    NvComputer m_Computer;
    QString m_MappingId;
    QString m_RemotePath;
    QString m_LocalPath;
    qint64 m_Size;
    ProgressCallback m_Progress;
    DoneCallback m_Done;
    std::atomic<bool> m_Paused{ false };
    std::atomic<bool> m_Cancelled{ false };
};

void Session::refreshTransferRemoteList()
{
    if (m_TransferWindow == nullptr || m_Computer == nullptr) {
        return;
    }
    if (m_TransferRemoteListBusy) {
        return;
    }
    m_TransferRemoteListBusy = true;
    m_TransferWindow->setRemoteBusy(true);

    // The listing runs on a worker: FileMappingClient blocks on its socket and
    // this is the thread that renders video and handles input.
    NvComputer computer = *m_Computer;
    QPointer<Session> guard(this);
    QThreadPool::globalInstance()->start(new TransferRemoteListTask(
        std::move(computer), [guard](bool ok, const QVector<TransferWindow::RemoteEntry>& entries,
                                     const QString& error) {
            if (guard == nullptr) {
                return;
            }
            // Queued back to the session thread: the callback runs on the
            // worker, and touching widgets from there is a crash.
            QMetaObject::invokeMethod(
                guard.data(),
                [guard, ok, entries, error]() {
                    if (guard == nullptr || guard->m_TransferWindow == nullptr) {
                        return;
                    }
                    guard->m_TransferRemoteListBusy = false;
                    if (!ok) {
                        guard->m_TransferWindow->setRemoteEntries(
                            QVector<TransferWindow::RemoteEntry>(),
                            QObject::tr("Host sharing unavailable"));
                        guard->m_TransferWindow->showError(error);
                        return;
                    }
                    guard->m_TransferWindow->setRemoteEntries(
                        entries, QObject::tr("%1 items · read only").arg(entries.size()));
                },
                Qt::QueuedConnection);
        }));
}

void Session::restoreCaptureAfterTransferWindow()
{
    if (!m_WasCapturedBeforeTransferWindow) {
        return;
    }
    m_WasCapturedBeforeTransferWindow = false;
    if (m_InputHandler != nullptr && isStreamingWindowVisible()) {
        m_InputHandler->setCaptureActive(true);
    }
}

namespace {

// Where a fetched host file lands. The clipboard helper uses the same folder for
// its transfers, so a user who fetches from either route looks in one place.
QString transferDownloadDirectory()
{
    const QString downloads = QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);
    const QString base = downloads.isEmpty() ? QDir::homePath() : downloads;
    return QDir(base).filePath(QStringLiteral("Sunshine Transfers"));
}

// A file name that is safe on Windows: no separators, no reserved characters,
// no trailing dots or spaces, and short enough for the longest common limit.
QString transferSafeFileName(const QString& name)
{
    static const QRegularExpression unsafe(QStringLiteral("[\\\\/:*?\"<>|]"));
    QString safe = name;
    safe.remove(unsafe);
    while (safe.endsWith(QLatin1Char('.')) || safe.endsWith(QLatin1Char(' '))) {
        safe.chop(1);
    }
    if (safe.isEmpty()) {
        safe = QStringLiteral("download");
    }
    return safe.left(180);
}

} // namespace

void Session::updateTransferQueueFromEvent(const ClipboardIpc::TransferEvent& event)
{
    // The queue is only driven by events the transport actually produced, so a
    // row never claims a state nothing is backing. Uplink rows are created here
    // because the offer id is assigned in the helper, not in this process.
    if (m_TransferQueue == nullptr || event.id.isEmpty()) {
        return;
    }
    const bool upload = event.direction == ClipboardIpc::TransferDirection::Upload;
    const TransferItem::Direction direction =
        upload ? TransferItem::Direction::Upload : TransferItem::Direction::Download;

    if (!m_TransferQueue->contains(event.id)) {
        if (event.state != ClipboardIpc::TransferState::Started) {
            return;
        }
        const QString name =
            upload && event.count > 1 ? tr("%1 files").arg(event.count) : event.name;
        m_TransferQueue->add(name, direction, event.size);
    }
    const TransferItem* item = m_TransferQueue->find(event.id);
    if (item == nullptr) {
        return;
    }
    switch (event.state) {
    case ClipboardIpc::TransferState::Started:
        m_TransferQueue->setState(event.id, TransferItem::State::Running);
        break;
    case ClipboardIpc::TransferState::Progress:
        m_TransferQueue->setProgress(event.id, event.bytes, event.size);
        m_TransferQueue->setState(event.id, TransferItem::State::Running);
        break;
    case ClipboardIpc::TransferState::Finished:
        m_TransferQueue->setState(event.id, TransferItem::State::Completed);
        break;
    case ClipboardIpc::TransferState::Failed:
        m_TransferQueue->fail(event.id,
                              event.error.isEmpty() ? tr("Transfer failed") : event.error);
        break;
    }
}

void Session::showFileTransferWindow()
{
    if (m_TransferWindow == nullptr) {
        m_TransferWindow = new TransferWindow(nullptr);
        m_TransferQueue = new TransferQueue(m_TransferWindow);
        m_TransferUploadThrottle = std::make_unique<TransferThrottle>(0);
        m_TransferWindow->setQueue(m_TransferQueue);
        m_TransferWindow->setAttribute(Qt::WA_DeleteOnClose, false);

        connect(
            m_TransferWindow, &TransferWindow::rateLimitChanged, this,
            [this](qint64 bytesPerSecond) {
                m_TransferRateLimit = bytesPerSecond;
                showStreamingToast(
                    bytesPerSecond == 0
                        ? tr("Transfer limit off")
                        : tr("Transfer limit %1").arg(TransferWindow::formatRate(bytesPerSecond)),
                    1500);
            });
        connect(m_TransferWindow, &TransferWindow::uploadRequested, this,
                [this](const QStringList& paths) {
                    if (m_ClipboardHelper == nullptr) {
                        m_TransferWindow->showError(tr("Clipboard helper is not running."));
                        return;
                    }
                    ClipboardIpc::UploadFiles upload;
                    upload.paths = paths;
                    upload.intent = QStringLiteral("drop");
                    if (!m_ClipboardHelper->uploadFiles(upload)) {
                        m_TransferWindow->showError(tr("Could not ask the helper to send files."));
                        return;
                    }
                    // No row yet: the helper assigns the offer id and announces
                    // it with a Started event. Rows are created from that event,
                    // so the id Cancel sends back is one the helper knows.
                    m_TransferWindow->showStatus(
                        tr("Offering %1 item(s) to the host…").arg(paths.size()));
                });
        connect(
            m_TransferWindow, &TransferWindow::downloadRequested, this,
            [this](const QVector<TransferWindow::RemoteEntry>& entries) {
                if (m_Computer == nullptr || m_TransferQueue == nullptr) {
                    return;
                }
                const QString directory = transferDownloadDirectory();
                QDir().mkpath(directory);
                for (const TransferWindow::RemoteEntry& entry : entries) {
                    const QString baseName = QFileInfo(entry.remotePath).fileName().isEmpty()
                                                 ? entry.name
                                                 : QFileInfo(entry.remotePath).fileName();
                    const QString target = QDir(directory).filePath(transferSafeFileName(baseName));
                    const QString id = m_TransferQueue->add(
                        entry.name, TransferItem::Direction::Download, entry.size);
                    auto* task = new TransferDownloadTask(
                        *m_Computer, entry.mappingId, entry.remotePath, target, entry.size,
                        [this, id](qint64 written, qint64 total) {
                            QMetaObject::invokeMethod(
                                this,
                                [this, id, written, total]() {
                                    if (m_TransferQueue != nullptr) {
                                        m_TransferQueue->setProgress(id, written, total);
                                        m_TransferQueue->setState(id, TransferItem::State::Running);
                                    }
                                },
                                Qt::QueuedConnection);
                        },
                        [this, id](bool ok, const QString& path, const QString& error) {
                            QMetaObject::invokeMethod(
                                this,
                                [this, id, ok, path, error]() {
                                    if (m_TransferQueue == nullptr) {
                                        return;
                                    }
                                    if (ok) {
                                        m_TransferQueue->setState(id,
                                                                  TransferItem::State::Completed);
                                        if (m_TransferWindow != nullptr) {
                                            m_TransferWindow->showStatus(tr("Saved %1").arg(path));
                                        }
                                    } else {
                                        m_TransferQueue->fail(id, error);
                                    }
                                },
                                Qt::QueuedConnection);
                        });
                    // Pause and cancel reach the worker through the flag and
                    // the queue state, so the copy stops between chunks
                    // instead of tearing a socket mid-response.
                    m_TransferTasks.insert(id, static_cast<void*>(task));
                    QThreadPool::globalInstance()->start(task);
                }
            });
        connect(m_TransferWindow, &TransferWindow::pauseRequested, this,
                [this](const QString& id, bool paused) {
                    if (m_TransferQueue == nullptr) {
                        return;
                    }
                    const TransferItem* item = m_TransferQueue->find(id);
                    if (item == nullptr) {
                        return;
                    }
                    bool applied = true;
                    if (item->direction == TransferItem::Direction::Download) {
                        // The helper owns the reply; it aborts it and keeps the
                        // .part file, then re-requests the remainder on resume.
                        applied = m_ClipboardHelper != nullptr &&
                                  m_ClipboardHelper->setTransferPaused(id, paused);
                    } else if (m_TransferUploadThrottle != nullptr) {
                        // Uploads are answered chunk by chunk through a streaming
                        // device, so pausing is the throttle going to zero rather
                        // than a socket being closed.
                        m_TransferUploadThrottle->setPaused(paused);
                    } else {
                        applied = false;
                    }
                    if (!applied) {
                        m_TransferWindow->showError(tr("Could not pause this transfer right now."));
                        return;
                    }
                    m_TransferQueue->setState(id, paused ? TransferItem::State::Paused
                                                         : TransferItem::State::Running);
                });
        connect(m_TransferWindow, &TransferWindow::cancelRequested, this,
                [this](const QString& id) {
                    if (m_TransferQueue == nullptr) {
                        return;
                    }
                    const TransferItem* item = m_TransferQueue->find(id);
                    if (item == nullptr) {
                        return;
                    }
                    if (item->direction == TransferItem::Direction::Download) {
                        // The worker stops on its own flag; the socket it owns
                        // cannot be aborted from this thread.
                        // The map stores an opaque pointer because the task
                        // type lives in this file; the cast is safe here and
                        // only here, which is why the member is not in the header.
                        if (auto* task = static_cast<TransferDownloadTask*>(
                                m_TransferTasks.value(id, nullptr))) {
                            task->setCancelled(true);
                        }
                        m_TransferTasks.remove(id);
                    } else if (m_ClipboardHelper != nullptr) {
                        m_ClipboardHelper->cancelTransfers();
                    }
                    m_TransferQueue->setState(id, TransferItem::State::Cancelled);
                });
        connect(m_TransferWindow, &TransferWindow::refreshRemoteRequested, this,
                [this]() { refreshTransferRemoteList(); });
        connect(m_TransferWindow, &TransferWindow::closeRequested, this, [this]() {
            m_TransferWindow->hide();
            restoreCaptureAfterTransferWindow();
        });
    }

    m_TransferWindow->setLocalDirectory(m_TransferWindow->localDirectory());
    m_TransferWindow->setRemoteEntries(QVector<TransferWindow::RemoteEntry>(),
                                       tr("Desktop · read only"));
    refreshTransferRemoteList();
    // Same hand-off the overlay menu performs: while a normal window owns the
    // pointer the stream must stop capturing it, or the cursor stays locked to
    // the streaming window and the transfer window cannot be clicked at all.
    m_WasCapturedBeforeTransferWindow =
        m_InputHandler != nullptr &&
        (m_InputHandler->cancelMouseHoldRelease() || m_InputHandler->isCaptureActive());
    if (m_WasCapturedBeforeTransferWindow) {
        m_InputHandler->setCaptureActive(false);
    }
    SDL_FlushEvent(SDL_MOUSEMOTION);
    m_TransferWindow->show();
    m_TransferWindow->raise();
    m_TransferWindow->activateWindow();
}

void Session::updateFileMappingMenuState()
{
    if (m_MenuPanel) {
        m_MenuPanel->updateFileMappingState(m_FileMappingState, m_FileMappingDetail);
    }
}

bool Session::openFileMappingMountPath()
{
    if (m_FileMappingMountPath.isEmpty()) {
        appendFileMappingDiagnostic(
                QStringLiteral("finder_reveal.skip"),
                QStringLiteral("empty_mount_path"),
                m_Computer ? m_Computer->uuid : QString(),
                m_FileMappingSessionId);
        return false;
    }

    const QString markerPath = QDir(m_FileMappingMountPath).filePath(QStringLiteral("README.txt"));
    appendFileMappingDiagnostic(
            QStringLiteral("finder_reveal.start"),
            QStringLiteral("mount_path=%1 marker=%2 marker_exists=%3")
                    .arg(m_FileMappingMountPath,
                         markerPath,
                         QFileInfo::exists(markerPath) ? QStringLiteral("true") : QStringLiteral("false")),
            m_Computer ? m_Computer->uuid : QString(),
            m_FileMappingSessionId);

#if defined(Q_OS_MACOS)
    if (QFileInfo::exists(markerPath) &&
            QProcess::startDetached(QStringLiteral("/usr/bin/open"),
                                    { QStringLiteral("-R"),
                                      markerPath })) {
        appendFileMappingDiagnostic(
            QStringLiteral("finder_reveal.open_r"),
            QStringLiteral("launched=true navigation_verified=false marker=%1").arg(markerPath),
            m_Computer ? m_Computer->uuid : QString(), m_FileMappingSessionId);
        return true;
    }
    if (QProcess::startDetached(QStringLiteral("/usr/bin/open"),
                                { m_FileMappingMountPath })) {
        appendFileMappingDiagnostic(
            QStringLiteral("finder_reveal.open_folder"),
            QStringLiteral("launched=true navigation_verified=false mount_path=%1")
                .arg(m_FileMappingMountPath),
            m_Computer ? m_Computer->uuid : QString(), m_FileMappingSessionId);
        return true;
    }
#elif defined(Q_OS_WIN32) || defined(Q_OS_WIN)
    const auto launchExplorer = [this](const QString& event, const QString& nativeArguments) {
        QProcess explorer;
        explorer.setProgram(QStringLiteral("explorer.exe"));
        explorer.setNativeArguments(nativeArguments);
        const bool launched = explorer.startDetached();
        appendFileMappingDiagnostic(
            event,
            QStringLiteral("launched=%1 navigation_verified=false program=explorer.exe "
                           "native_arguments=%2 error=%3")
                .arg(launched ? QStringLiteral("true") : QStringLiteral("false"), nativeArguments,
                     launched ? QString() : explorer.errorString()),
            m_Computer ? m_Computer->uuid : QString(), m_FileMappingSessionId);
        return launched;
    };

    // Explorer requires /select, outside the quoted path, unlike Qt's argv quoting.
    if (QFileInfo::exists(markerPath) &&
        launchExplorer(
            QStringLiteral("explorer_reveal.open_select"),
            QStringLiteral("/select,\"%1\"").arg(QDir::toNativeSeparators(markerPath)))) {
        return true;
    }
    if (launchExplorer(
            QStringLiteral("explorer_reveal.open_folder"),
            QStringLiteral("\"%1\"").arg(QDir::toNativeSeparators(m_FileMappingMountPath)))) {
        return true;
    }
#endif

    const bool requestAccepted =
        QDesktopServices::openUrl(QUrl::fromLocalFile(m_FileMappingMountPath));
    appendFileMappingDiagnostic(
        QStringLiteral("finder_reveal.desktop_services"),
        QStringLiteral("request_accepted=%1 navigation_verified=false mount_path=%2")
            .arg(requestAccepted ? QStringLiteral("true") : QStringLiteral("false"),
                 m_FileMappingMountPath),
        m_Computer ? m_Computer->uuid : QString(), m_FileMappingSessionId);
    return requestAccepted;
}

void Session::requestRuntimeBitrateChange(int bitrateKbps)
{
    if (!m_Computer) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Cannot change runtime bitrate: no m_Computer");
        return;
    }
    if (m_ShouldExit || m_ConnectionCancel || m_ConnectionInterrupted || m_ReconnectInProgress ||
        m_SuppressConnectionErrorDialog || m_PendingStreamQuality || m_PendingStreamConfiguration ||
        m_LiveResolutionTransaction.isActive()) {
        showStreamingToast(tr("Another stream change is already in progress"));
        return;
    }

    // Coalesce rapid slider commits. A worker applying earlier values picks
    // up the newest pending one via startRuntimeBitrateWorker() on finish,
    // so the synchronous HTTP request never runs on the stream loop.
    m_PendingRuntimeBitrateKbps.store(bitrateKbps, std::memory_order_release);
    if (m_RuntimeBitrateInFlight.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    m_LastRuntimeBitrateApplied.store(-1, std::memory_order_release);
    startRuntimeBitrateWorker();
}

void Session::startRuntimeBitrateWorker()
{
    // Snapshot the connection under lock; the worker never touches Session
    // or NvComputer (same pattern as startRemoteUsb()).
    NvAddress address;
    uint16_t httpsPort;
    QString uuid;
    QSslCertificate certificate;
    {
        QReadLocker locker(&m_Computer->lock);
        address = m_Computer->activeAddress;
        httpsPort = m_Computer->activeHttpsPort;
        uuid = m_Computer->uuid;
        certificate = m_Computer->serverCert;
    }

    // Build clientname the same way as openConnection() does for /launch
    QString clientname = QHostInfo::localHostName();
    if (!uuid.isEmpty()) {
        QString pairname = NvComputer::getPairname(uuid);
        if (!pairname.isEmpty()) {
            clientname = pairname;
        }
    }

    auto bitrateToApply = std::make_shared<int>(
        m_PendingRuntimeBitrateKbps.exchange(0, std::memory_order_acq_rel));
    auto appliedBitrate = std::make_shared<std::atomic_int>(-1);
    const Uint32 connectionGeneration = m_ConnectionGeneration.load(std::memory_order_acquire);
    const uint64_t abrGeneration = m_AbrRuntime->generation();

    auto worker = QThread::create([bitrateToApply, appliedBitrate, address, httpsPort,
                                   uuid, certificate, clientname] {
        try {
            NvHTTP http(address, httpsPort, certificate, true, nullptr, uuid);
            QString args = QString("bitrate=%1&clientname=%2")
                               .arg(*bitrateToApply)
                               .arg(clientname);
            QString response = http.openConnectionToString(
                http.m_BaseUrlHttps,
                "bitrate",
                args,
                5000,
                NvHTTP::NVLL_VERBOSE);
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Runtime bitrate change to %d kbps: %s",
                        *bitrateToApply,
                        response.toUtf8().constData());
            appliedBitrate->store(*bitrateToApply);
        }
        catch (const GfeHttpResponseException& e) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Runtime bitrate change failed (HTTP): %s",
                         e.toQString().toUtf8().constData());
        }
        catch (const QtNetworkReplyException& e) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Runtime bitrate change failed (Network): %s",
                         e.toQString().toUtf8().constData());
        }
        catch (...) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Runtime bitrate change failed: unknown error");
        }
    });
    connect(worker, &QThread::finished, this,
            [this, appliedBitrate, connectionGeneration, abrGeneration]() {
                finishRuntimeBitrateChange(appliedBitrate->load(), connectionGeneration,
                                           abrGeneration);
            });
    connect(worker, &QThread::finished, worker, &QObject::deleteLater);
    worker->start();
}

void Session::finishRuntimeBitrateChange(int applied, Uint32 connectionGeneration,
                                         uint64_t abrGeneration)
{
    const auto connectionIsCurrent = [this, connectionGeneration] {
        return m_ConnectionGeneration.load(std::memory_order_acquire) == connectionGeneration &&
               !m_ConnectionCancel.load(std::memory_order_acquire) && !m_ShouldExit &&
               !m_ConnectionInterrupted.load(std::memory_order_acquire) &&
               !m_ReconnectInProgress.load(std::memory_order_acquire) &&
               !m_SuppressConnectionErrorDialog;
    };
    if (!connectionIsCurrent()) {
        m_PendingRuntimeBitrateKbps.store(0, std::memory_order_release);
        m_LastRuntimeBitrateApplied.store(-1, std::memory_order_release);
        m_RuntimeBitrateInFlight.store(false, std::memory_order_release);
        return;
    }

    const bool abrGenerationCurrent = m_AbrRuntime->generation() == abrGeneration;
    const bool accepted =
        applied > 0 && abrGenerationCurrent && m_AbrRuntime->setBitrate(abrGeneration, applied);
    if (applied > 0 && !accepted) {
        m_LastRuntimeBitrateApplied.store(-1, std::memory_order_release);
    } else if (accepted) {
        m_LastRuntimeBitrateApplied.store(applied, std::memory_order_release);
        showStreamingToast(tr("Bitrate: %1").arg(OverlayMenuPanel::formatBitrateKbps(applied)));
    }

    if (m_PendingRuntimeBitrateKbps.load(std::memory_order_acquire) != 0) {
        startRuntimeBitrateWorker();
        return;
    }

    const int lastApplied = m_LastRuntimeBitrateApplied.exchange(-1, std::memory_order_acq_rel);
    if (lastApplied > 0 && connectionIsCurrent() && m_AbrRuntime->generation() == abrGeneration) {
        m_StreamConfig.bitrate = lastApplied;
        if (m_StreamQualityOverride) {
            m_StreamQualityOverride->bitrateKbps = lastApplied;
        }
    }
    if (applied <= 0 && connectionIsCurrent()) {
        showStreamingToast(tr("The requested bitrate change failed"), 5000);
    }
    m_RuntimeBitrateInFlight.store(false, std::memory_order_release);
    if (m_PendingRuntimeBitrateKbps.load(std::memory_order_acquire) != 0 &&
        !m_RuntimeBitrateInFlight.exchange(true, std::memory_order_acq_rel)) {
        startRuntimeBitrateWorker();
    }
}

void Session::startSunshineAbr()
{
    stopSunshineAbr();
    auto job =
        m_AbrRuntime->begin(m_Preferences->enableSunshineAbr && m_Computer, m_StreamConfig.bitrate);
    m_LastAbrFeedbackTicks = SDL_GetTicks();
    const auto baseline = m_StatsModel.snapshot(LiGetMicroseconds());
    m_LastAbrFramesTotal = baseline.sessionFramesTotal;
    m_LastAbrFramesDropped = baseline.sessionFramesNetworkDropped;
    m_LastAbrStatsSequence = baseline.sequence;
    if (!job.cancelled->load()) {
        QThreadPool::globalInstance()->start(new AbrConfigureTask(
            m_Computer->activeAddress, m_Computer->activeHttpsPort, m_Computer->serverCert,
            m_Computer->uuid, m_AbrRuntime, std::move(job), m_Preferences->bitrateKbps));
    }
}

void Session::stopSunshineAbr()
{
    m_AbrRuntime->stop();
    if (const auto job = m_AbrRuntime->takeDisableJob(); job && m_Computer) {
        // Do not cancel this bound cleanup with the old generation. The host
        // rejects its token if a replacement allocation already exists.
        QThreadPool::globalInstance()->start(
            new AbrDisableTask(m_Computer->activeAddress, m_Computer->activeHttpsPort,
                               m_Computer->serverCert, m_Computer->uuid, job->sessionToken));
    }
}

void Session::startFileMappingUxProbe()
{
    appendFileMappingDiagnostic(
            QStringLiteral("ux_probe.request"),
            QStringLiteral("current_state=%1").arg(fileMappingStateName(m_FileMappingState)),
            m_Computer ? m_Computer->uuid : QString(),
            m_FileMappingSessionId);

    m_FileMappingState = OverlayMenuPanel::FileMappingState::Checking;
    m_FileMappingDetail = tr("Checking");
    m_FileMappingToast = tr("Checking host file sharing...");
    m_FileMappingToastPending = false;
    updateFileMappingMenuState();

    if (m_Computer == nullptr) {
        m_FileMappingState = OverlayMenuPanel::FileMappingState::Unavailable;
        m_FileMappingDetail = tr("Unavailable");
        m_FileMappingToast = tr("Host file sharing is not available.");
        appendFileMappingDiagnostic(
                QStringLiteral("ux_probe.no_computer"),
                m_FileMappingToast,
                QString(),
                m_FileMappingSessionId);
        updateFileMappingMenuState();
        return;
    }

    NvComputer computerSnapshot;
    {
        QReadLocker locker(&m_Computer->lock);
        computerSnapshot = *m_Computer;
    }

    m_FileMappingProbeState = std::make_shared<FileMappingUx::ProbeState>();
    FileMappingUx::startCapabilityProbe(std::move(computerSnapshot),
                                        m_FileMappingProbeState,
                                        2500);
}

void Session::processFileMappingUxProbeResult()
{
    if (!m_FileMappingProbeState) {
        return;
    }

    bool available = false;
    bool error = false;
    QString detail;
    QString message;
    QString diagnosticsPath;
    {
        QMutexLocker locker(&m_FileMappingProbeState->lock);
        if (!m_FileMappingProbeState->pending) {
            return;
        }
        m_FileMappingProbeState->pending = false;
        available = m_FileMappingProbeState->available;
        error = m_FileMappingProbeState->error;
        detail = m_FileMappingProbeState->detail;
        message = m_FileMappingProbeState->message;
        diagnosticsPath = m_FileMappingProbeState->diagnosticsPath;
    }

    m_FileMappingState = available ? OverlayMenuPanel::FileMappingState::Available :
                         error ? OverlayMenuPanel::FileMappingState::Error :
                         OverlayMenuPanel::FileMappingState::Unavailable;
    m_FileMappingDetail = detail;
    m_FileMappingToast = message;
    m_FileMappingToastPending = available;
    updateFileMappingMenuState();

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "File mapping UX probe: state=%d detail=%s message=%s diagnostics=%s",
                static_cast<int>(m_FileMappingState),
                m_FileMappingDetail.toUtf8().constData(),
                m_FileMappingToast.toUtf8().constData(),
                diagnosticsPath.toUtf8().constData());

    if (m_FileMappingToastPending) {
        m_FileMappingToastPending = false;
        showStreamingToast(m_FileMappingToast, 2500);
    }
}

void Session::startFileMappingMount()
{
    appendFileMappingDiagnostic(
            QStringLiteral("mount.request"),
            QStringLiteral("current_state=%1 existing_task=%2 mount_path=%3")
                    .arg(fileMappingStateName(m_FileMappingState),
                         m_FileMappingMountState ? QStringLiteral("true") : QStringLiteral("false"),
                         m_FileMappingMountPath),
            m_Computer ? m_Computer->uuid : QString(),
            m_FileMappingSessionId);

    if (m_FileMappingMountState) {
        showStreamingToast(tr("Preparing host files..."), 2000);
        return;
    }

    if (!m_FileMappingMountPath.isEmpty()) {
        openFileMappingMountPath();
        showStreamingToast(tr("Opening host files..."), 2000);
        return;
    }

    m_FileMappingState = OverlayMenuPanel::FileMappingState::Mounting;
    m_FileMappingDetail = tr("Preparing");
    m_FileMappingToast = tr("Preparing host files...");
    m_FileMappingToastPending = false;
    updateFileMappingMenuState();
    showStreamingToast(m_FileMappingToast, 2000);

    if (m_Computer == nullptr) {
        m_FileMappingState = OverlayMenuPanel::FileMappingState::Unavailable;
        m_FileMappingDetail = tr("Unavailable");
        m_FileMappingToast = tr("Host file sharing is not available.");
        appendFileMappingDiagnostic(
                QStringLiteral("mount.no_computer"),
                m_FileMappingToast,
                QString(),
                m_FileMappingSessionId);
        updateFileMappingMenuState();
        return;
    }

    NvComputer computerSnapshot;
    {
        QReadLocker locker(&m_Computer->lock);
        computerSnapshot = *m_Computer;
    }

    m_FileMappingMountState = std::make_shared<FileMappingUx::MountState>();
    FileMappingUx::startMount(std::move(computerSnapshot),
                              m_FileMappingSessionId,
                              m_FileMappingMountState,
                              8000);
}

void Session::processFileMappingMountResult()
{
    if (!m_FileMappingMountState) {
        return;
    }

    bool ok = false;
    QString detail;
    QString message;
    QString displayPath;
    QString diagnosticsPath;
    {
        QMutexLocker locker(&m_FileMappingMountState->lock);
        if (!m_FileMappingMountState->pending) {
            return;
        }
        m_FileMappingMountState->pending = false;
        ok = m_FileMappingMountState->ok;
        detail = m_FileMappingMountState->detail;
        message = m_FileMappingMountState->message;
        displayPath = m_FileMappingMountState->displayPath;
        diagnosticsPath = m_FileMappingMountState->diagnosticsPath;
    }
    m_FileMappingMountState.reset();

    appendFileMappingDiagnostic(
            QStringLiteral("mount.result"),
            QStringLiteral("ok=%1 detail=%2 message=%3 display_path=%4 diagnostics=%5")
                    .arg(ok ? QStringLiteral("true") : QStringLiteral("false"),
                         detail,
                         message,
                         displayPath,
                         diagnosticsPath),
            m_Computer ? m_Computer->uuid : QString(),
            m_FileMappingSessionId);

    if (ok && !displayPath.isEmpty()) {
        m_FileMappingMountPath = displayPath;
        m_FileMappingState = OverlayMenuPanel::FileMappingState::Open;
        m_FileMappingDetail = detail.isEmpty() ? tr("Open") : detail;
        m_FileMappingToast = message.isEmpty() ? tr("Host files are ready.") : message;
        updateFileMappingMenuState();
        const bool opened = openFileMappingMountPath();
        showStreamingToast(opened
                           ? m_FileMappingToast
                           : tr("Host files are ready, but the folder did not open. Check %1.").arg(m_FileMappingMountPath),
                           3000);
    }
    else {
        m_FileMappingMountPath.clear();
        m_FileMappingState = OverlayMenuPanel::FileMappingState::Error;
        m_FileMappingDetail = detail.isEmpty() ? tr("Error") : detail;
        m_FileMappingToast = message.isEmpty() ? tr("Host files could not be opened.") : message;
        updateFileMappingMenuState();
        showStreamingToast(m_FileMappingToast, 4500);
    }
}

void Session::cleanupFileMappingMount()
{
    appendFileMappingDiagnostic(
            QStringLiteral("mount.cleanup"),
            QStringLiteral("mount_path=%1").arg(m_FileMappingMountPath),
            m_Computer ? m_Computer->uuid : QString(),
            m_FileMappingSessionId);
    m_FileMappingMountState.reset();
    const QString mountPath = m_FileMappingMountPath;
    m_FileMappingMountPath.clear();
    if (!mountPath.isEmpty()) {
        const bool generatedMirrorPath = isMoonlightGeneratedFileMappingMirrorPath(mountPath);
#if defined(Q_OS_MACOS)
        if (generatedMirrorPath) {
            QProcess::execute(QStringLiteral("/sbin/umount"), { mountPath });
        }
#endif
        if (generatedMirrorPath) {
            const bool removed = QDir(mountPath).removeRecursively();
            appendFileMappingDiagnostic(
                    removed ? QStringLiteral("mount.cleanup.delete")
                            : QStringLiteral("mount.cleanup.delete_failed"),
                    QStringLiteral("mount_path=%1").arg(mountPath),
                    m_Computer ? m_Computer->uuid : QString(),
                    m_FileMappingSessionId);
        }
        else {
            appendFileMappingDiagnostic(
                    QStringLiteral("mount.cleanup.skip_delete"),
                    QStringLiteral("mount_path=%1 reason=outside_moonlight_mirror").arg(mountPath),
                    m_Computer ? m_Computer->uuid : QString(),
                    m_FileMappingSessionId);
        }
    }
}

void Session::startFileMappingSmokeProbe()
{
    if (qEnvironmentVariableIntValue("MOONLIGHT_FILE_MAPPING_SMOKE") == 0) {
        return;
    }

    if (m_Computer == nullptr) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "File mapping smoke skipped: no active computer");
        return;
    }

    const QString mappingId = QString::fromLocal8Bit(qgetenv("MOONLIGHT_FILE_MAPPING_SMOKE_MAPPING")).trimmed();
    const QString path = QString::fromLocal8Bit(qgetenv("MOONLIGHT_FILE_MAPPING_SMOKE_PATH")).trimmed();
    if (mappingId.isEmpty() || path.isEmpty()) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "File mapping smoke skipped: set MOONLIGHT_FILE_MAPPING_SMOKE_MAPPING and MOONLIGHT_FILE_MAPPING_SMOKE_PATH");
        return;
    }

    const int timeoutMs = readBoundedEnvInt("MOONLIGHT_FILE_MAPPING_SMOKE_TIMEOUT_MS", 5000, 1000, 60000);
    const int offset = readBoundedEnvInt("MOONLIGHT_FILE_MAPPING_SMOKE_OFFSET", 0, 0, 1024 * 1024 * 1024);
    const int length = readBoundedEnvInt("MOONLIGHT_FILE_MAPPING_SMOKE_LENGTH", 4096, 1, 1024 * 1024);

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Starting file mapping smoke probe: mapping=%s path=%s",
                mappingId.toUtf8().constData(),
                path.toUtf8().constData());

    NvComputer computerSnapshot;
    {
        QReadLocker locker(&m_Computer->lock);
        computerSnapshot = *m_Computer;
    }

    QThreadPool::globalInstance()->start(new FileMappingSmokeTask(std::move(computerSnapshot),
                                                                  mappingId,
                                                                  path,
                                                                  static_cast<quint64>(offset),
                                                                  static_cast<quint32>(length),
                                                                  timeoutMs));
}

void Session::sendSunshineAbrFeedback()
{
    if (!m_Computer) {
        return;
    }

    const auto stats = m_StatsModel.snapshot(LiGetMicroseconds());
    if (!stats.valid || stats.sequence == m_LastAbrStatsSequence) {
        return;
    }
    auto job = m_AbrRuntime->beginFeedback();
    if (!job) {
        return;
    }

    const uint64_t totalFrames = stats.sessionFramesTotal >= m_LastAbrFramesTotal
                                     ? stats.sessionFramesTotal - m_LastAbrFramesTotal
                                     : stats.sessionFramesTotal;
    const uint64_t lostFrames = stats.sessionFramesNetworkDropped >= m_LastAbrFramesDropped
                                    ? stats.sessionFramesNetworkDropped - m_LastAbrFramesDropped
                                    : stats.sessionFramesNetworkDropped;
    m_LastAbrFramesTotal = stats.sessionFramesTotal;
    m_LastAbrFramesDropped = stats.sessionFramesNetworkDropped;
    m_LastAbrStatsSequence = stats.sequence;

    // The API's packetLoss field carries post-FEC frame loss as a congestion proxy.
    // RTP_VIDEO_STATS failure counters are only incremented by the audio queue.
    const double packetLoss =
        totalFrames > 0 ? qMin(100.0, static_cast<double>(lostFrames) * 100.0 / totalFrames) : 0.0;
    const int droppedFrames =
        static_cast<int>(qMin(lostFrames, uint64_t((std::numeric_limits<int>::max)())));

    uint32_t rtt = 0;
    uint32_t rttVariance = 0;
    LiGetEstimatedRttInfo(&rtt, &rttVariance);

    QThreadPool::globalInstance()->start(
        new AbrFeedbackTask(m_Computer->activeAddress, m_Computer->activeHttpsPort,
                            m_Computer->serverCert, m_Computer->uuid, packetLoss, rtt,
                            stats.decodedFps, droppedFrames, m_AbrRuntime, std::move(*job)));
}

void Session::notifyMouseEmulationMode(bool enabled)
{
    m_MouseEmulationRefCount += enabled ? 1 : -1;
    SDL_assert(m_MouseEmulationRefCount >= 0);

    // We re-use the status update overlay for mouse mode notification
    if (m_MouseEmulationRefCount > 0) {
        m_OverlayManager.updateOverlayText(
            Overlay::OverlayStatusUpdate,
            QStringLiteral("Gamepad mouse mode active\nLong press %1 to deactivate")
                .arg(gamepadStartButtonName(m_InputHandler->getGamepadUiStyle()))
                .toUtf8()
                .constData());
        m_OverlayManager.setOverlayState(Overlay::OverlayStatusUpdate, true);
    } else {
        m_OverlayManager.setOverlayState(Overlay::OverlayStatusUpdate, false);
    }
}

void Session::updateDualSenseHapticsControllerTarget()
{
    if (m_DualSenseHapticsRenderer != nullptr) {
        SDL_JoystickID instanceId = -1;
        const auto controller =
            m_InputHandler != nullptr
                ? m_InputHandler->getDualSenseHapticsControllerNumber(&instanceId)
                : -1;
        m_DualSenseHapticsRenderer->setControllerTarget(controller, instanceId);
    }
}

void Session::handleSdlUserEvent(const SDL_UserEvent& event)
{
    static_assert(sizeof(DualSenseOutputReport) == 47, "SDL DualSense effect payload layout");
    switch (event.code) {
    case SDL_CODE_FRAME_READY:
        if (m_VideoDecoder != nullptr) {
            m_VideoDecoder->renderFrameOnMainThread();
        }
        break;
    case SDL_CODE_FLUSH_WINDOW_EVENT_BARRIER:
        m_FlushingWindowEventsRef--;
        break;
    case SDL_CODE_PYROWAVE_FATAL: {
        // PyroWave gave up after its bounded recovery. End the stream with
        // the failing stage; the codec is never switched mid-stream.
        QString* reason = static_cast<QString*>(event.data2);
        m_UnexpectedTermination = true;
        m_ConnectionCancel = true;
        emit displayLaunchError(
            PyrowaveVideoDecoder::fatalErrorText((int)(intptr_t)event.data1, *reason));
        delete reason;

        SDL_Event quitEvent = {};
        quitEvent.type = SDL_QUIT;
        quitEvent.quit.timestamp = SDL_GetTicks();
        pushEventOrWarn(quitEvent);
        break;
    }
    case SDL_CODE_PYROWAVE_FALLBACK_NOTICE:
        showStreamingToast(PyrowaveVideoDecoder::fallbackNotice((int)(intptr_t)event.data1), 8000);
        break;
    case SDL_CODE_GAMECONTROLLER_RUMBLE:
        if (m_DualSenseHapticsRenderer != nullptr &&
            m_DualSenseHapticsRenderer->hasControl((uint16_t)(uintptr_t)event.data1))
            break;
        m_InputHandler->rumble((uint16_t)(uintptr_t)event.data1,
                               (uint16_t)((uintptr_t)event.data2 >> 16),
                               (uint16_t)((uintptr_t)event.data2 & 0xFFFF));
        break;
    case SDL_CODE_GAMECONTROLLER_RUMBLE_TRIGGERS:
        m_InputHandler->rumbleTriggers((uint16_t)(uintptr_t)event.data1,
                                       (uint16_t)((uintptr_t)event.data2 >> 16),
                                       (uint16_t)((uintptr_t)event.data2 & 0xFFFF));
        break;
    case SDL_CODE_GAMECONTROLLER_SET_MOTION_EVENT_STATE:
        m_InputHandler->setMotionEventState((uint16_t)(uintptr_t)event.data1,
                                            (uint8_t)((uintptr_t)event.data2 >> 16),
                                            (uint16_t)((uintptr_t)event.data2 & 0xFFFF));
        break;
    case SDL_CODE_GAMECONTROLLER_SET_CONTROLLER_LED: {
        DualSenseOutputReport report{};
        report.validFlag1 = 4;
        report.lightbarRed = (uint8_t)((uintptr_t)event.data2 >> 16);
        report.lightbarGreen = (uint8_t)((uintptr_t)event.data2 >> 8);
        report.lightbarBlue = (uint8_t)((uintptr_t)event.data2);
        if (m_DualSenseHapticsRenderer != nullptr &&
            m_DualSenseHapticsRenderer->submitEffect((uint16_t)(uintptr_t)event.data1, &report,
                                                     sizeof(report)))
            break;
        m_InputHandler->setControllerLED(
            (uint16_t)(uintptr_t)event.data1, (uint8_t)((uintptr_t)event.data2 >> 16),
            (uint8_t)((uintptr_t)event.data2 >> 8), (uint8_t)((uintptr_t)event.data2));
        break;
    }
    case SDL_CODE_GAMECONTROLLER_SET_ADAPTIVE_TRIGGERS:
        if (m_DualSenseHapticsRenderer != nullptr &&
            m_DualSenseHapticsRenderer->submitEffect((uint16_t)(uintptr_t)event.data1, event.data2,
                                                     sizeof(DualSenseOutputReport))) {
            SDL_free(event.data2);
            break;
        }
        m_InputHandler->setAdaptiveTriggers((uint16_t)(uintptr_t)event.data1,
                                            (DualSenseOutputReport*)event.data2);
        break;
    case SDL_CODE_FLUSH_TOUCHPAD_FRAME:
        m_InputHandler->flushPendingTouchpadFrameEvent();
        break;
    case SDL_CODE_RESOLUTION_CHANGED:
        handleHostResolutionReport((int)(uintptr_t)event.data1, (int)(uintptr_t)event.data2,
                                   event.windowID);
        break;
    case SDL_CODE_LIVE_RESOLUTION_FIRST_FRAME:
        handleLiveResolutionFirstFrame((Uint32)(uintptr_t)event.data1);
        break;
    case SDL_CODE_FLUSH_CURSOR_VISIBILITY:
        if (m_InputHandler != nullptr) {
            m_InputHandler->flushPendingRemoteCursorHide();
        }
        break;
    case SDL_CODE_CURSOR_UPDATE: {
        std::shared_ptr<RemoteCursorUpdate> cursorUpdate;
        {
            std::lock_guard<std::mutex> lock(m_CursorUpdateMutex);
            cursorUpdate.swap(m_PendingCursorUpdate);
            m_CursorUpdateEventQueued = false;
        }
        if (cursorUpdate != nullptr && m_InputHandler != nullptr) {
            m_InputHandler->updateRemoteCursor(*cursorUpdate);
        }
        break;
    }
#if defined(Q_OS_WIN32) || defined(Q_OS_DARWIN) || defined(HAVE_LINUX_DISPLAY_EVENT_MONITOR)
    case SDL_CODE_PROCESS_QT_OVERLAY_EVENTS:
        // The actual Qt processing happens after SDL dispatch below.
        // Keeping this event side-effect free also coalesces bursts of
        // native button messages without re-entering Qt from platform code.
        break;
#endif
    case SDL_CODE_APPLY_STREAM_QUALITY:
        // The stream loop handles this before calling here. Reaching this
        // means a reconnect is already running, so drop the request.
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Ignoring stream quality change requested during a reconnect");
        m_PendingStreamQuality.reset();
        break;
    case SDL_CODE_APPLY_STREAM_CONFIGURATION:
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Ignoring stream configuration change requested during a reconnect");
        m_PendingStreamConfiguration.reset();
        reportStreamConfigurationNotApplied(tr("a stream reconnect is already in progress"));
        break;
    default:
        SDL_assert(false);
    }
}

class AsyncConnectionStartThread : public QThread
{
public:
    AsyncConnectionStartThread(Session* session) : QThread(nullptr), m_Session(session)
    {
        setObjectName("Async Conn Start");
    }

    void run() override { m_Session->m_AsyncConnectionSuccess = m_Session->startConnectionAsync(); }

    Session* m_Session;
};

void Session::requestStreamQualityChange(const OverlayMenuPanel::StreamQualityRequest& request)
{
    // This runs inside the stream loop's Qt overlay event processing.
    // Restart the connection from the loop itself, not from the callback.
    if (m_PendingStreamConfiguration || m_RuntimeBitrateInFlight ||
        m_LiveResolutionTransaction.isActive() || m_SuppressConnectionErrorDialog) {
        showStreamingToast(tr("Another stream change is already in progress"));
        return;
    }
    m_HasFailedLiveResolution = false;
    m_FailedLiveResolutionCurrent = QSize();
    m_StreamQualityResultMessage.clear();
    m_PendingStreamQuality = request;
    SDL_Event event = {};
    event.type = SDL_USEREVENT;
    event.user.code = SDL_CODE_APPLY_STREAM_QUALITY;
    pushEventOrWarn(event);
}

void Session::updateStreamQualityMenuState()
{
    if (m_MenuPanel == nullptr) {
        return;
    }

    OverlayMenuPanel::StreamQualityState state;
    state.resolution =
        m_LiveResolutionTransaction.isActive() && m_LiveResolutionTransaction.isExplicit()
            ? m_LiveResolutionTransaction.current()
        : m_HasFailedLiveResolution && m_FailedLiveResolutionCurrent.isValid()
            ? m_FailedLiveResolutionCurrent
            : QSize(m_ActiveVideoWidth, m_ActiveVideoHeight);
    state.fps = m_ActiveVideoFrameRate > 0 ? m_ActiveVideoFrameRate : m_StreamConfig.fps;
    state.hostSupportsLiveResolution =
        m_ResolutionMatch.hostSupported && m_ResolutionMatch.streamsDisplay1To1;
    state.hostDisplaySize = m_ResolutionMatch.hostDisplaySize;
    state.resolutionOperationBusy = m_PendingStreamQuality || m_PendingStreamConfiguration ||
                                    m_LiveResolutionTransaction.isActive() ||
                                    m_RuntimeBitrateInFlight || m_SuppressConnectionErrorDialog;
    state.liveRequestPending =
        m_LiveResolutionTransaction.isActive() && m_LiveResolutionTransaction.isExplicit();
    state.pendingResolution =
        state.liveRequestPending ? m_LiveResolutionTransaction.target() : QSize();
    state.resultMessage = m_StreamQualityResultMessage;
    state.canRetryLiveResolution = m_HasFailedLiveResolution && !state.resolutionOperationBusy;
    state.retryLiveResolutionEnabled =
        state.canRetryLiveResolution && m_FailedLiveResolution.fps == state.fps &&
        StreamQuality::canApplyLiveResolution(
            QSize(m_FailedLiveResolution.width, m_FailedLiveResolution.height),
            { state.hostSupportsLiveResolution, m_ResolutionMatch.hostDisplaySize, state.resolution,
              false });
    state.canReconnectStreamQuality = m_HasFailedLiveResolution && !state.resolutionOperationBusy;
    state.failedResolution = QSize(m_FailedLiveResolution.width, m_FailedLiveResolution.height);
    state.failedFps = m_FailedLiveResolution.fps;
    if (m_Window != nullptr) {
        SDL_DisplayMode mode;
        SDL_Rect safeArea;
        const int displayIndex = SDL_GetWindowDisplayIndex(m_Window);
        if (displayIndex >= 0 &&
            StreamUtils::getNativeDesktopMode(displayIndex, &mode, &safeArea)) {
            state.nativeResolution = QSize(mode.w, mode.h);
        }
        state.displayHz = StreamUtils::getDisplayRefreshRate(m_Window);
    }
    m_MenuPanel->updateStreamQualityState(state);
    updateStreamConfigurationMenuState();
}

void Session::updateStreamConfigurationMenuState()
{
    if (m_MenuPanel == nullptr) {
        return;
    }

    const StatsSnapshot stats = m_StatsModel.snapshot(LiGetMicroseconds());
    OverlayMenuPanel::StreamConfigurationState state;
    state.currentCodec = stats.codec.isEmpty() ? tr("Not reported") : stats.codec;
    const bool hdrActive = stats.codec.contains(QStringLiteral("HDR"), Qt::CaseInsensitive);
    if (!hdrActive) {
        state.currentHdr = tr("Off");
    } else if (stats.codec.contains(QStringLiteral("HLG"), Qt::CaseInsensitive) ||
               m_StreamConfig.hdrMode == StreamingPreferences::HDR_HLG) {
        state.currentHdr = tr("HLG");
    } else {
        state.currentHdr = tr("PQ");
    }
    state.currentAudio = m_OriginalAudioConfig.channelCount > 0
                             ? tr("%1 channels").arg(m_OriginalAudioConfig.channelCount)
                             : tr("Not reported");
    state.requestedCodec = m_RequestedStreamConfiguration.codec;
    state.requestedHdrMode = m_RequestedStreamConfiguration.hdrMode;
    state.requestedAudioConfig = m_RequestedStreamConfiguration.audioConfig;
    state.pyrowaveSelected = state.requestedCodec == StreamingPreferences::VCC_FORCE_PYROWAVE;
    state.pyrowaveAvailable = PyrowaveRuntime::get().isAvailable();
    state.nextStreamCodec = m_Preferences->videoCodecConfig;
    state.busy = m_RuntimeBitrateInFlight || m_PendingStreamQuality ||
                 m_LiveResolutionTransaction.isActive() || m_SuppressConnectionErrorDialog;
    if (m_PendingStreamConfiguration) {
        state.pending = true;
        state.pendingCodec = m_PendingStreamConfiguration->codec;
        state.pendingHdrMode = m_PendingStreamConfiguration->hdrMode;
        state.pendingAudioConfig = m_PendingStreamConfiguration->audioConfig;
    }
    state.resultMessage = m_StreamConfigurationResultMessage;
    m_MenuPanel->updateStreamConfigurationState(state);
}

bool Session::prepareStreamConfiguration(
    const OverlayMenuPanel::StreamConfigurationRequest& request,
    PreparedStreamConfiguration& prepared, QString& failureReason)
{
    const auto fail = [&failureReason](const QString& reason) {
        failureReason = reason;
        return false;
    };

    const bool pyrowaveSelected = request.codec == StreamingPreferences::VCC_FORCE_PYROWAVE;
    if (pyrowaveSelected !=
        (m_RequestedStreamConfiguration.codec == StreamingPreferences::VCC_FORCE_PYROWAVE)) {
        return fail(tr("Changing to or from PyroWave requires a new stream"));
    }
    if (request.codec < StreamingPreferences::VCC_AUTO ||
        request.codec > StreamingPreferences::VCC_FORCE_PYROWAVE ||
        (request.hdrMode != 0 && request.hdrMode != StreamingPreferences::HDR_PQ &&
         request.hdrMode != StreamingPreferences::HDR_HLG) ||
        request.audioConfig < StreamingPreferences::AC_STEREO ||
        request.audioConfig > StreamingPreferences::AC_714_SURROUND) {
        return fail(tr("The requested stream settings are invalid"));
    }
    prepared.streamConfig = m_StreamConfig;
    if (m_ActiveVideoWidth > 0 && m_ActiveVideoHeight > 0) {
        prepared.streamConfig.width = m_ActiveVideoWidth;
        prepared.streamConfig.height = m_ActiveVideoHeight;
    }
    if (m_ActiveVideoFrameRate > 0) {
        prepared.streamConfig.fps = m_ActiveVideoFrameRate;
    }
    prepared.streamConfig.hdrMode = request.hdrMode;
    switch (request.audioConfig) {
    case StreamingPreferences::AC_STEREO:
        prepared.streamConfig.audioConfiguration = AUDIO_CONFIGURATION_STEREO;
        break;
    case StreamingPreferences::AC_51_SURROUND:
        prepared.streamConfig.audioConfiguration = AUDIO_CONFIGURATION_51_SURROUND;
        break;
    case StreamingPreferences::AC_71_SURROUND:
        prepared.streamConfig.audioConfiguration = AUDIO_CONFIGURATION_71_SURROUND;
        break;
    case StreamingPreferences::AC_714_SURROUND:
        prepared.streamConfig.audioConfiguration = AUDIO_CONFIGURATION_714_SURROUND;
        break;
    default:
        return fail(tr("The requested audio configuration is invalid"));
    }

    SDL_Window* testWindow = StreamUtils::createTestWindow();
    if (testWindow == nullptr) {
        return fail(tr("Couldn't create a decoder test window"));
    }
    const auto destroyTestWindow = [&testWindow]() {
        if (testWindow != nullptr) {
            SDL_DestroyWindow(testWindow);
            testWindow = nullptr;
        }
    };

    prepared.pyrowaveRequested = pyrowaveSelected && m_PyrowaveRequested;
    if (prepared.pyrowaveRequested) {
        PyrowavePreflightRequest preflightRequest;
        preflightRequest.window = testWindow;
        preflightRequest.width = prepared.streamConfig.width;
        preflightRequest.height = prepared.streamConfig.height;
        preflightRequest.frameRate = prepared.streamConfig.fps;
        preflightRequest.hdrMode = request.hdrMode;
        const PyrowavePreflightResult preflight = PyrowaveVideoDecoder::preflight(preflightRequest);
        if (!preflight.ok) {
            destroyTestWindow();
            return fail(PyrowaveVideoDecoder::launchErrorText(preflight.reason));
        }
    }

    SupportedVideoFormatList& formats = prepared.videoFormats;
    formats.clear();
    formats.append(VIDEO_FORMAT_AV1_HIGH10_444);
    formats.append(VIDEO_FORMAT_AV1_MAIN10);
    formats.append(VIDEO_FORMAT_H265_REXT10_444);
    formats.append(VIDEO_FORMAT_H265_MAIN10);
    formats.append(VIDEO_FORMAT_AV1_HIGH8_444);
    formats.append(VIDEO_FORMAT_AV1_MAIN8);
    formats.append(VIDEO_FORMAT_H265_REXT8_444);
    formats.append(VIDEO_FORMAT_H265);
    formats.append(VIDEO_FORMAT_H264_HIGH8_444);
    formats.append(VIDEO_FORMAT_H264);

    const bool enableYuv444 = m_Preferences->enableYUV444 && !prepared.pyrowaveRequested;
    StreamingPreferences::VideoCodecConfig effectiveCodec =
        static_cast<StreamingPreferences::VideoCodecConfig>(request.codec);
    prioritizeVideoFormats(formats, effectiveCodec, testWindow, request.hdrMode != 0, enableYuv444,
                           prepared.streamConfig.width, prepared.streamConfig.height,
                           prepared.streamConfig.fps, m_Computer->gfeVersion);

    formats.removeByMask(~formats.maskByServerCodecModes(m_Computer->serverCodecModeSupport));
    applyVideoFormatServerRestrictions(formats, m_Computer->serverCodecModeSupport,
                                       m_Computer->maxLumaPixelsHEVC, effectiveCodec);
    if (request.hdrMode != 0) {
        // Unlike launch, this operation must either negotiate HDR or report an
        // explicit SDR fallback; do not silently keep 8-bit candidates here.
        formats.removeByMask(~VIDEO_FORMAT_MASK_10BIT);
    }
    if (enableYuv444 && !(m_Computer->serverCodecModeSupport & SCM_MASK_YUV444)) {
        prepared.resultMessage = tr("Your host PC doesn't support YUV 4:4:4 streaming");
    } else if (enableYuv444 && !formats.isEmpty() &&
               !(formats.front() & VIDEO_FORMAT_MASK_YUV444)) {
        prepared.resultMessage =
            tr("Your host PC doesn't support YUV 4:4:4 streaming for the selected codec");
    }
    for (int i = 0; i < formats.size();) {
        const DecoderAvailability availability = getDecoderAvailability(
            testWindow, m_Preferences->videoDecoderSelection, formats[i],
            prepared.streamConfig.width, prepared.streamConfig.height, prepared.streamConfig.fps);
        if (availability == DecoderAvailability::None ||
            (m_Preferences->videoDecoderSelection == StreamingPreferences::VDS_FORCE_HARDWARE &&
             availability != DecoderAvailability::Hardware)) {
            formats.removeAt(i);
        } else {
            ++i;
        }
    }

    if (formats.isEmpty() && request.hdrMode == 0) {
        formats.append(VIDEO_FORMAT_H264);
    }

    if (formats.isEmpty()) {
        if (request.hdrMode != 0) {
            destroyTestWindow();
            OverlayMenuPanel::StreamConfigurationRequest sdrRequest = request;
            sdrRequest.hdrMode = 0;
            QString sdrFailureReason;
            if (prepareStreamConfiguration(sdrRequest, prepared, sdrFailureReason)) {
                prepared.resultMessage = tr("HDR was unavailable; the stream continued in SDR");
                return true;
            }
            return fail(tr("HDR is unavailable and SDR fallback failed: %1").arg(sdrFailureReason));
        }
        destroyTestWindow();
        return fail(tr("No compatible video format and decoder are available"));
    }

    IVideoDecoder* decoder = nullptr;
    if (!chooseDecoder(m_Preferences->videoDecoderSelection, m_Preferences->rendererSelection,
                       testWindow, formats.front(), prepared.streamConfig.width,
                       prepared.streamConfig.height, prepared.streamConfig.fps, false, false, false,
                       false, true, decoder)) {
        destroyTestWindow();
        return fail(tr("The selected renderer cannot decode the requested video format"));
    }

    prepared.streamConfig.supportedVideoFormats = formats.front();
    prepared.videoCallbacks = m_VideoCallbacks;
    prepared.videoCallbacks.capabilities = decoder->getDecoderCapabilities();
    if (prepared.pyrowaveRequested) {
        prepared.videoCallbacks.capabilities =
            PyrowaveVideoDecoder::advertisedCapabilities(prepared.videoCallbacks.capabilities);
        prepared.streamConfig.supportedVideoFormats = PyrowaveVideoDecoder::advertisedVideoFormats(
            prepared.streamConfig.supportedVideoFormats);
    }
    if (prepared.videoCallbacks.capabilities & CAPABILITY_PULL_RENDERER) {
        prepared.videoCallbacks.submitDecodeUnit = nullptr;
    } else {
        prepared.videoCallbacks.submitDecodeUnit = drSubmitDecodeUnit;
    }
    if (!Utils::getEnvironmentVariableOverride("COLOR_SPACE_OVERRIDE",
                                               &prepared.streamConfig.colorSpace)) {
        prepared.streamConfig.colorSpace = decoder->getDecoderColorspace();
    }
    if (!Utils::getEnvironmentVariableOverride("COLOR_RANGE_OVERRIDE",
                                               &prepared.streamConfig.colorRange)) {
        prepared.streamConfig.colorRange = decoder->getDecoderColorRange();
    }
    delete decoder;
    destroyTestWindow();

    if (prepared.streamConfig.audioConfiguration != m_StreamConfig.audioConfiguration &&
        !testAudio(prepared.streamConfig.audioConfiguration)) {
        if (CHANNEL_COUNT_FROM_AUDIO_CONFIGURATION(prepared.streamConfig.audioConfiguration) <= 2 ||
            !testAudio(AUDIO_CONFIGURATION_STEREO)) {
            return fail(tr("The requested audio channels are unavailable on this device"));
        }
        prepared.streamConfig.audioConfiguration = AUDIO_CONFIGURATION_STEREO;
        if (!prepared.resultMessage.isEmpty()) {
            prepared.resultMessage += QStringLiteral("; ");
        }
        prepared.resultMessage +=
            tr("Audio fell back to stereo; check the negotiated channel count");
    }
    prepared.audioCallbacks = m_AudioCallbacks;
    prepared.audioCallbacks.capabilities =
        getAudioRendererCapabilities(prepared.streamConfig.audioConfiguration);
    return true;
}

void Session::applyPreparedStreamConfiguration()
{
    if (!m_PreparedStreamConfiguration) {
        return;
    }

    const PreparedStreamConfiguration& prepared = *m_PreparedStreamConfiguration;
    m_StreamConfig = prepared.streamConfig;
    m_SupportedVideoFormats = prepared.videoFormats;
    m_VideoCallbacks = prepared.videoCallbacks;
    m_AudioCallbacks = prepared.audioCallbacks;
    m_PyrowaveRequested = prepared.pyrowaveRequested;
}

void Session::requestStreamConfigurationChange(
    const OverlayMenuPanel::StreamConfigurationRequest& request)
{
    if (m_ConnectionInterrupted || m_ConnectionCancel || m_ShouldExit) {
        reportStreamConfigurationNotApplied(tr("the connection is no longer available"));
        return;
    }
    if (m_PendingStreamConfiguration || m_PendingStreamQuality || m_RuntimeBitrateInFlight ||
        m_LiveResolutionTransaction.isActive() || m_SuppressConnectionErrorDialog) {
        showStreamingToast(tr("Another stream change is already in progress"));
        return;
    }
    m_PendingStreamConfiguration = request;
    SDL_Event event = {};
    event.type = SDL_USEREVENT;
    event.user.code = SDL_CODE_APPLY_STREAM_CONFIGURATION;
    if (!pushEventOrWarn(event)) {
        m_PendingStreamConfiguration.reset();
        reportStreamConfigurationNotApplied(tr("could not queue the apply request"));
    }
}

void Session::reportStreamConfigurationNotApplied(const QString& reason)
{
    m_StreamConfigurationResultMessage = tr("Not applied: %1").arg(reason);
    showStreamingToast(m_StreamConfigurationResultMessage, 5000);
    updateStreamConfigurationMenuState();
}

bool Session::applyPendingStreamConfigurationChange()
{
    if (!m_PendingStreamConfiguration) {
        return true;
    }
    const OverlayMenuPanel::StreamConfigurationRequest request = *m_PendingStreamConfiguration;
    if (m_ShouldExit || m_ConnectionCancel || m_ConnectionInterrupted) {
        m_PendingStreamConfiguration.reset();
        reportStreamConfigurationNotApplied(tr("the connection is no longer available"));
        return !m_ShouldExit && !m_ConnectionCancel;
    }
    if (m_LiveResolutionTransaction.isActive() || m_RuntimeBitrateInFlight ||
        m_SuppressConnectionErrorDialog) {
        m_PendingStreamConfiguration.reset();
        reportStreamConfigurationNotApplied(tr("another stream change is already in progress"));
        return true;
    }

    PreparedStreamConfiguration prepared;
    QString failureReason;
    if (!prepareStreamConfiguration(request, prepared, failureReason)) {
        m_PendingStreamConfiguration.reset();
        reportStreamConfigurationNotApplied(failureReason);
        return true;
    }

    m_PreparedStreamConfiguration = std::move(prepared);
    m_StreamConfigurationResultMessage.clear();
    showStreamingToast(tr("Reconnecting with requested codec, HDR and audio settings"), 2500);
    const QString preparationResult = m_PreparedStreamConfiguration->resultMessage;
    bool teardownStarted = false;
    if (tryReconnect(ReconnectReason::StreamQualityChange, &teardownStarted)) {
        m_PreparedStreamConfiguration.reset();
        m_PendingStreamConfiguration.reset();
        m_RequestedStreamConfiguration = request;
        m_StreamConfigurationResultMessage =
            preparationResult.isEmpty()
                ? tr("Reconnect complete; negotiated values are shown above")
                : preparationResult;
        updateStreamQualityMenuState();
        updateConnectionMenuInfo();
        updateStreamConfigurationMenuState();
        return true;
    }

    m_PreparedStreamConfiguration.reset();
    m_PendingStreamConfiguration.reset();
    if (m_ShouldExit) {
        return false;
    }
    if (!teardownStarted) {
        reportStreamConfigurationNotApplied(tr("the connection stopped before the request began"));
        return !m_ConnectionCancel;
    }
    m_StreamConfigurationResultMessage = tr("Reconnect failed; the session ended");
    emit displayLaunchError(
        tr("Couldn't reconnect with the requested codec, HDR, and audio settings. The host "
           "didn't accept the new settings or stopped responding, so the session ended."));
    updateStreamConfigurationMenuState();
    return false;
}

bool Session::tryApplyStreamQualityLive(const StreamQuality::Settings& target)
{
    const QSize currentSize(m_ActiveVideoWidth, m_ActiveVideoHeight);
    m_HasExplicitStreamQualityOverride = true;
    m_ResolutionMatch.explicitOverride = true;
    const Uint32 now = SDL_GetTicks();
    const StreamQuality::LiveResolutionState liveState{
        m_ResolutionMatch.hostSupported && m_ResolutionMatch.streamsDisplay1To1,
        m_ResolutionMatch.hostDisplaySize,
        currentSize,
        m_LiveResolutionTransaction.isActive() || m_PendingStreamConfiguration ||
            m_SuppressConnectionErrorDialog,
    };
    if (!StreamQuality::canApplyLiveResolution(target.resolution(), liveState) ||
        target.fps != m_ActiveVideoFrameRate ||
        !m_LiveResolutionTransaction.begin(
            m_ConnectionGeneration.load(), currentSize, target.resolution(), now,
            StreamQuality::LiveResolutionTransaction::ExplicitTimeoutMs, true)) {
        m_StreamQualityResultMessage =
            tr("Live resolution is no longer available; choose Reconnect explicitly");
        m_HasFailedLiveResolution = true;
        m_FailedLiveResolution = target;
        m_FailedLiveResolutionCurrent = currentSize;
        showStreamingToast(m_StreamQualityResultMessage, 5000);
        updateStreamQualityMenuState();
        return false;
    }

    m_LiveResolutionTargetSettings = target;
    m_LiveResolutionAwaitingFirstFrame = false;
    m_ResolutionMatch.oneShot = false;
    m_ResolutionMatch.deadline = 0;
    m_ResolutionMatch.deferred = false;
    m_ResolutionMatch.explicitOverride = true;
    m_ResolutionMatch.lastAttemptTicks = now;
    m_ResolutionMatch.requestedSize = target.resolution();
    m_ResolutionMatch.requestTicks = now;
    m_StreamQualityResultMessage.clear();

    const int result = LiSendResolutionChangeRequest(target.width, target.height);
    if (result != LI_RESOLUTION_CHANGE_OK) {
        m_LiveResolutionTransaction.cancel();
        m_ResolutionMatch.requestedSize = QSize();
        m_ResolutionMatch.requestTicks = 0;
        if (result == LI_RESOLUTION_CHANGE_ERR_UNSUPPORTED) {
            m_ResolutionMatch.hostSupported = false;
        }
        m_HasFailedLiveResolution = true;
        m_FailedLiveResolution = target;
        m_FailedLiveResolutionCurrent = currentSize;
        m_StreamQualityResultMessage =
            tr("Host rejected the live resolution request (%1); choose Retry or Reconnect")
                .arg(result);
        showStreamingToast(m_StreamQualityResultMessage, 5000);
        updateStreamQualityMenuState();
        return false;
    }

    showStreamingToast(tr("Requesting %1; brief video reset, host may refuse")
                           .arg(StreamQuality::resolutionName(target.resolution())),
                       5000);
    updateStreamQualityMenuState();
    return true;
}

bool Session::applyPendingStreamQualityChange()
{
    if (!m_PendingStreamQuality) {
        return true;
    }
    const OverlayMenuPanel::StreamQualityRequest request = *m_PendingStreamQuality;
    m_PendingStreamQuality.reset();

    const int currentFps = m_ActiveVideoFrameRate > 0 ? m_ActiveVideoFrameRate : m_StreamConfig.fps;
    const bool liveFpsKnown = m_ActiveVideoFrameRate > 0;
    const StreamQuality::Settings current{ m_ActiveVideoWidth, m_ActiveVideoHeight, currentFps,
                                           m_StreamConfig.bitrate };
    StreamQuality::Settings target = current;
    if (request.resolution.isValid()) {
        target.width = request.resolution.width();
        target.height = request.resolution.height();
    }
    if (request.fps > 0) {
        target.fps = request.fps;
    }
    StreamQuality::Change change = StreamQuality::diff(current, target);
    if (change.needsRestart()) {
        target.bitrateKbps = StreamQuality::bitrateForSwitch(
            m_Preferences->autoAdjustBitrate, current.bitrateKbps,
            StreamingPreferences::getDefaultBitrate(target.width, target.height, target.fps,
                                                    m_Preferences->enableYUV444));
        change = StreamQuality::diff(current, target);
    }

    const QString summary =
        tr("%1 at %2 FPS").arg(StreamQuality::resolutionName(target.resolution())).arg(target.fps);

    if (m_LiveResolutionTransaction.isActive() || m_PendingStreamConfiguration ||
        m_RuntimeBitrateInFlight || m_SuppressConnectionErrorDialog) {
        showStreamingToast(tr("Another stream change is already in progress"));
        updateStreamQualityMenuState();
        return true;
    }

    const StreamQuality::LiveResolutionState liveState{
        m_ResolutionMatch.hostSupported && m_ResolutionMatch.streamsDisplay1To1,
        m_ResolutionMatch.hostDisplaySize,
        QSize(m_ActiveVideoWidth, m_ActiveVideoHeight),
        m_LiveResolutionTransaction.isActive() || m_PendingStreamConfiguration ||
            m_RuntimeBitrateInFlight || m_SuppressConnectionErrorDialog,
    };
    if (request.forceLive &&
        (!liveFpsKnown || target.fps != currentFps ||
         !StreamQuality::canApplyLiveResolution(target.resolution(), liveState))) {
        m_HasExplicitStreamQualityOverride = true;
        m_ResolutionMatch.explicitOverride = true;
        m_HasFailedLiveResolution = true;
        m_FailedLiveResolution = target;
        m_FailedLiveResolutionCurrent = current.resolution();
        m_StreamQualityResultMessage =
            tr("Live is no longer eligible; choose Reconnect explicitly");
        showStreamingToast(m_StreamQualityResultMessage, 5000);
        updateStreamQualityMenuState();
        return true;
    }
    const StreamQuality::Path path =
        request.forceReconnect || (change.resolution && !liveFpsKnown)
            ? StreamQuality::Path::Reconnect
        : request.forceLive ? StreamQuality::Path::LiveResolution
                            : StreamQuality::choosePath(change, liveState, target.resolution());
    if (path == StreamQuality::Path::Busy) {
        showStreamingToast(tr("Another resolution or stream change is in progress"), 3500);
        return true;
    }

    if (request.saveAsDefault) {
        // The saved value is the exact stream size, so don't scale it again.
        m_Preferences->width = target.width;
        m_Preferences->height = target.height;
        m_Preferences->fps = target.fps;
        m_Preferences->streamResolutionScale = false;
        m_Preferences->save();
    }

    switch (path) {
    case StreamQuality::Path::None:
        if (request.saveAsDefault) {
            showStreamingToast(tr("Saved %1 as the default").arg(summary), 2500);
        }
        return true;
    case StreamQuality::Path::LiveBitrate:
        requestRuntimeBitrateChange(target.bitrateKbps);
        return true;
    case StreamQuality::Path::LiveResolution:
        tryApplyStreamQualityLive(target);
        return true;
    case StreamQuality::Path::Busy:
        showStreamingToast(tr("Another resolution or stream change is in progress"), 3500);
        return true;
    case StreamQuality::Path::Reconnect:
        break;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Restarting stream for quality change: %dx%dx%d -> %dx%dx%d (%d kbps)",
                current.width, current.height, current.fps, target.width, target.height, target.fps,
                target.bitrateKbps);

    // Reconnect fallback: stop the stream and resume the same app with the
    // new configuration. The window, fullscreen state, input handler and
    // overlays all stay; the decoder is recreated for the new stream.
    m_StreamConfig.width = target.width;
    m_StreamConfig.height = target.height;
    m_StreamConfig.fps = target.fps;
    m_StreamConfig.bitrate = target.bitrateKbps;
    m_StreamQualityOverride = target;
    m_HasExplicitStreamQualityOverride = true;
    if (m_InputHandler != nullptr) {
        m_InputHandler->setStreamDimensions(target.width, target.height);
    }

    if (tryReconnect(ReconnectReason::StreamQualityChange)) {
        m_HasFailedLiveResolution = false;
        m_FailedLiveResolutionCurrent = QSize();
        m_StreamQualityResultMessage.clear();
        showStreamingToast(request.saveAsDefault
                               ? tr("Now streaming at %1 (saved as default)").arg(summary)
                               : tr("Now streaming at %1").arg(summary),
                           2500);
        updateStreamQualityMenuState();
        return true;
    }

    if (m_ShouldExit) {
        // The user cancelled the switch; end the session without an error.
        return false;
    }

    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Stream quality change to %dx%dx%d failed",
                 target.width, target.height, target.fps);
    emit displayLaunchError(tr("Couldn't switch the stream to %1. The host didn't accept the "
                               "new settings or stopped responding, so the session ended.")
                                .arg(summary));
    return false;
}

bool Session::tryReconnect(ReconnectReason reason, bool* teardownStarted)
{
    if (teardownStarted != nullptr) {
        *teardownStarted = false;
    }
    if (m_ShouldExit || m_ConnectionCancel ||
        (reason != ReconnectReason::ConnectionLost && m_ConnectionInterrupted)) {
        return false;
    }
    const bool qualityChange = reason == ReconnectReason::StreamQualityChange;
    m_RecoveryShowToast = !qualityChange;
    const int64_t now = RecoveryBudget::nowMs();
    const bool budgetStarted = qualityChange ? m_RecoveryBudget.beginFresh(now, 30000)
                                             : m_RecoveryBudget.begin(now, 60000);
    if (!budgetStarted) {
        return false;
    }
    if (qualityChange) {
        m_ExplicitRestartRecovery = false;
        m_RecoveryFrameReceived = false;
    }
    m_ReconnectInProgress = true;
    struct ReconnectGuard
    {
        std::atomic<bool>& active;
        ~ReconnectGuard() { active = false; }
    } guard{ m_ReconnectInProgress };
    m_RecoveryBudget.disarmFrames();
    // Drop any forwarded USB device so the reconnect starts from a clean state.
    teardownUsbTunnel();

    // Release any locally tracked pressed keys before tearing down the dead connection.
    // If the old control stream is still partly alive, this gives the host one last
    // chance to clear stuck key state before reconnecting.
    if (m_InputHandler != nullptr) {
        m_InputHandler->raiseAllKeys(false, true);
    }

    // The decoder can only be used between LiStartConnection() and
    // LiStopConnection(), so tear it down before stopping the dead connection.
    SDL_LockMutex(m_DecoderLock);
    delete m_VideoDecoder;
    m_VideoDecoder = nullptr;
    SDL_UnlockMutex(m_DecoderLock);

    // Stop ABR feedback (startConnectionAsync() restarts it) and the dead connection
    stopSunshineAbr();
    stopControllerRumbleAtConnectionBoundary(m_InputHandler);
    if (m_DualSenseHapticsRenderer != nullptr) {
        m_DualSenseHapticsRenderer->setControllerTarget(-1);
    }
    LiStopConnection();
    if (teardownStarted != nullptr) {
        *teardownStarted = true;
    }
    stopControllerRumbleAtConnectionBoundary(m_InputHandler);
    if (m_DualSenseHapticsRenderer != nullptr) {
        m_DualSenseHapticsRenderer->reset();
    }
    if (m_LiveResolutionTransaction.isActive()) {
        if (m_LiveResolutionTransaction.isExplicit()) {
            m_HasFailedLiveResolution = true;
            m_FailedLiveResolution = m_LiveResolutionTargetSettings;
            m_FailedLiveResolutionCurrent = m_LiveResolutionTransaction.current();
            m_StreamQualityResultMessage =
                tr("Connection changed before the live resolution result was confirmed");
        }
        m_LiveResolutionTransaction.cancel();
        m_LiveResolutionAwaitingFirstFrame = false;
        m_ResolutionMatch.requestTicks = 0;
        m_ResolutionMatch.requestedSize = QSize();
    }
    applyPreparedStreamConfiguration();

    // Total time budget for reconnect attempts before giving up. A quality
    // change talks to a host that was fine a moment ago, so give up sooner.
    int backoffMs = 1000;

    // Suppress connection error dialogs during silent retries
    m_SuppressConnectionErrorDialog = true;

    bool reconnected = false;
    bool cancelled = false;
    std::vector<std::pair<QSize, Uint32>> deferredResolutions;

    // Returns true if the user wants to cancel the reconnect (close/quit/Esc)
    auto isCancelEvent = [](const SDL_Event& ev) -> bool {
        if (ev.type == SDL_QUIT) {
            return true;
        }
        if (ev.type == SDL_WINDOWEVENT && ev.window.event == SDL_WINDOWEVENT_CLOSE) {
            return true;
        }
        if (ev.type == SDL_KEYDOWN && ev.key.keysym.sym == SDLK_ESCAPE) {
            return true;
        }
        return false;
    };

    auto handleReconnectEvent = [this, &isCancelEvent,
                                 &deferredResolutions](SDL_Event& ev) -> bool {
        if (isCancelEvent(ev)) {
            return true;
        }

        if (ev.type == SDL_USEREVENT) {
            if (ev.user.code == SDL_CODE_CONNECTION_INTERRUPTED) {
                return false;
            }
            // Replay every report after drSetup() finishes. The first fixes
            // the scale; keeping only the latest loses that connection's truth.
            if (ev.user.code == SDL_CODE_RESOLUTION_CHANGED) {
                deferredResolutions.emplace_back(
                    QSize((int)(uintptr_t)ev.user.data1, (int)(uintptr_t)ev.user.data2),
                    ev.user.windowID);
            } else {
                handleSdlUserEvent(ev.user);
            }
            return false;
        }

        if (m_InputHandler != nullptr &&
            (ev.type == SDL_CONTROLLERDEVICEADDED ||
             ev.type == SDL_CONTROLLERDEVICEREMOVED)) {
            m_InputHandler->handleControllerDeviceEvent(&ev.cdevice, false);
            updateDualSenseHapticsControllerTarget();
        }
        return false;
    };

    auto processReconnectQtEvents = [this]() {
        if (m_Toast) {
            m_Toast->beginEventProcessing();
        }
        processQtOverlayEvents();
    };

    while (!cancelled && !m_ShouldExit && !m_ConnectionCancel &&
           m_RecoveryBudget.remainingMs(RecoveryBudget::nowMs()) > 0) {
        // Update the on-screen indicator (re-shown each attempt so it stays up)
        const int remainingMs = m_RecoveryBudget.remainingMs(RecoveryBudget::nowMs());
        const unsigned int remainingSeconds = (remainingMs + 999) / 1000;
        if (qualityChange) {
            showStreamingToast(tr("Switching to %1 at %2 FPS... (%3s)")
                                   .arg(StreamQuality::resolutionName(
                                       QSize(m_StreamConfig.width, m_StreamConfig.height)))
                                   .arg(m_StreamConfig.fps)
                                   .arg(remainingSeconds),
                               2500);
        } else {
            showStreamingToast(
                tr("Connection interrupted. Reconnecting... (%1s)").arg(remainingSeconds), 2500);
        }

        // Run the connection start on a worker thread and pump events while we wait
        m_AsyncConnectionSuccess = false;
        m_HasReceivedVideo = false;
        m_ConnectionInterrupted = false;
        m_RecoveryBudget.awaitRecoveredFrame();
        updateDualSenseHapticsControllerTarget();
        AsyncConnectionStartThread thread(this);
        thread.start();

        while (thread.isRunning()) {
            SDL_Event ev;
            while (SDL_PollEvent(&ev)) {
                if (handleReconnectEvent(ev)) {
                    cancelled = true;
                }
            }
            if (cancelled || m_ShouldExit) {
                m_ConnectionCancel = true;
            }
            interruptConnectionAttemptIfStopped();
            processReconnectQtEvents();
            SDL_Delay(10);
        }
        thread.wait();
        SDL_Event completionEvent;
        while (SDL_PollEvent(&completionEvent)) {
            if (handleReconnectEvent(completionEvent)) {
                cancelled = true;
                m_ConnectionCancel = true;
            }
        }

        if (cancelled || m_ShouldExit || m_ConnectionCancel ||
            m_RecoveryBudget.remainingMs(RecoveryBudget::nowMs()) <= 0) {
            break;
        }

        if (m_AsyncConnectionSuccess && !m_ConnectionInterrupted) {
            bool settingsFrameReceived = !qualityChange;
            if (qualityChange) {
                // moonlight-common-c has already called drSetup() with the new video
                // format, so the decoder still holds the old one. m_RecoveryFrameReceived
                // is only set from drSubmitDecodeUnit(), which returns DR_OK without
                // decoding while m_VideoDecoder is null or configured for the previous
                // size. Waiting for a frame before rebuilding the decoder therefore
                // deadlocks: no frame arrives, so the rebuild queued below would never
                // run, while the rebuild is what makes a decodable frame possible.
                //
                // Rebuild it here, synchronously, on the reconnect thread. The reset
                // event pushed after the loop cannot be used for this: exec() is not
                // running while tryReconnect() blocks, and this loop's SDL_PollEvent
                // would consume and drop the event anyway. Only the decoder is
                // replaced here; the window, VRR policy and input hooks are already at
                // their final state because the window itself did not change.
                if (rebuildDecoderForReconnect()) {
                    // Ask for an IDR so the new decoder starts from a key frame.
                    LiRequestIdrFrame();
                }

                while (!m_RecoveryFrameReceived && !m_ConnectionInterrupted && !cancelled &&
                       !m_ShouldExit && !m_ConnectionCancel &&
                       m_RecoveryBudget.remainingMs(RecoveryBudget::nowMs()) > 0) {
                    SDL_Event ev;
                    while (SDL_PollEvent(&ev)) {
                        if (handleReconnectEvent(ev)) {
                            cancelled = true;
                            m_ConnectionCancel = true;
                            break;
                        }
                    }
                    if (cancelled || m_ShouldExit || m_ConnectionCancel) {
                        break;
                    }
                    processReconnectQtEvents();
                    SDL_Delay(10);
                }
                settingsFrameReceived = m_RecoveryFrameReceived && !m_ConnectionInterrupted;
                if (!settingsFrameReceived &&
                    (!m_ConnectionInterrupted || cancelled || m_ShouldExit || m_ConnectionCancel ||
                     m_RecoveryBudget.remainingMs(RecoveryBudget::nowMs()) <= 0)) {
                    stopControllerRumbleAtConnectionBoundary(m_InputHandler);
                    LiStopConnection();
                    m_RecoveryBudget.reset();
                    if (!cancelled && !m_ShouldExit && !m_ConnectionCancel) {
                        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                                     "Settings reconnect received no video frame before timeout");
                    }
                    break;
                }
            }
            if (settingsFrameReceived) {
                reconnected = true;
                if (m_ClipboardHelper != nullptr) {
                    m_ClipboardHelper->updateHostContext();
                }
                if (m_InputHandler != nullptr) {
                    m_InputHandler->notifyHostOfConnectedGamepads();
                    // Keep the forwarded-key ledger until terminal session cleanup,
                    // in case this recovered connection drops before its key-up arrives.
                    m_InputHandler->raiseAllKeys(true, true);
                }
                break;
            }
        }

        // Failed: clean up the partial attempt and back off before retrying
        stopControllerRumbleAtConnectionBoundary(m_InputHandler);
        if (m_DualSenseHapticsRenderer != nullptr) {
            m_DualSenseHapticsRenderer->setControllerTarget(-1);
        }
        LiStopConnection();
        m_RecoveryBudget.disarmFrames();
        stopControllerRumbleAtConnectionBoundary(m_InputHandler);
        if (m_DualSenseHapticsRenderer != nullptr) {
            m_DualSenseHapticsRenderer->reset();
        }
        deferredResolutions.clear();

        const int64_t backoffUntil = RecoveryBudget::nowMs() + backoffMs;
        while (RecoveryBudget::nowMs() < backoffUntil &&
               m_RecoveryBudget.remainingMs(RecoveryBudget::nowMs()) > 0 && !m_ShouldExit &&
               !m_ConnectionCancel) {
            SDL_Event ev;
            while (SDL_PollEvent(&ev)) {
                if (handleReconnectEvent(ev)) {
                    cancelled = true;
                    break;
                }
            }
            if (cancelled) {
                break;
            }
            processReconnectQtEvents();
            SDL_Delay(10);
        }

        // Exponential backoff, capped at 8 seconds
        backoffMs = RecoveryBudget::nextBackoffMs(backoffMs);
    }

    m_SuppressConnectionErrorDialog = false;

    if (reconnected) {
        // moonlight-common-c has already called drSetup() with the new video
        // format. Recreate the decoder through the normal reset path.
        if (m_Window != nullptr) {
            SDL_Event resetEvent = {};
            resetEvent.type = SDL_RENDER_DEVICE_RESET;
            pushEventOrWarn(resetEvent);
        }

        // startConnectionAsync() reset the state for this connection. The host
        // may have reported multiple display sizes while we were connecting.
        for (const auto& report : deferredResolutions) {
            handleHostResolutionReport(report.first.width(), report.first.height(), report.second);
        }
        restoreResolutionMatchOverride();
        if (!qualityChange) {
            scheduleWindowResolutionMatch();
        }

        // Streaming is healthy again, so a subsequent SDL_QUIT is expected
        // to mean a real termination rather than another reconnect.
        m_UnexpectedTermination = false;

        // startConnectionAsync() may have requested a mic toggle for the
        // initial-launch path. The mic capture is client-side and was never
        // torn down, so don't toggle it off on reconnect.
        m_PendingMicToggle = false;

        // The stream loop can now recreate the decoder. Only its first real
        // host frame completes the outage and emits the recovered notification.
        updateStreamQualityMenuState();
        return true;
    }

    if (cancelled || m_ShouldExit) {
        m_ConnectionCancel = true;
        // User asked to quit during reconnect; honor it without an error dialog
        m_ShouldExit = true;
        m_UnexpectedTermination = false;
    }

    return false;
}

namespace {

struct HostConnectionInfoSnapshot
{
    QString address;
    QString appVersion;
    QString gfeVersion;
    int currentGameId = 0;
    int serverCodecModeSupport = 0;
};

struct PreparedServerInformation
{
    QByteArray address;
    QByteArray appVersion;
    QByteArray gfeVersion;
    QByteArray rtspSessionUrl;
    SERVER_INFORMATION info;
};

HostConnectionInfoSnapshot captureHostConnectionInfoSnapshot(NvComputer* computer)
{
    HostConnectionInfoSnapshot snapshot;

    QReadLocker lock(&computer->lock);
    snapshot.address = computer->activeAddress.address();
    snapshot.appVersion = computer->appVersion;
    snapshot.gfeVersion = computer->gfeVersion;
    snapshot.currentGameId = computer->currentGameId;
    snapshot.serverCodecModeSupport = computer->serverCodecModeSupport;

    return snapshot;
}

void updateHostConnectionInfoFromServerInfo(const QString& serverInfo, NvComputer* computer,
                                            HostConnectionInfoSnapshot* snapshot,
                                            const char* operation)
{
    QString refreshedCodecSupport = NvHTTP::getXmlString(serverInfo, "ServerCodecModeSupport");
    QString refreshedAppVersion = NvHTTP::getXmlString(serverInfo, "appversion");
    QString refreshedGfeVersion = NvHTTP::getXmlString(serverInfo, "GfeVersion");

    if (!refreshedCodecSupport.isEmpty()) {
        int refreshedServerCodecModeSupport = refreshedCodecSupport.toInt();

        if (refreshedServerCodecModeSupport != snapshot->serverCodecModeSupport) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Host codec mode support changed after %s: %d -> %d", operation,
                        snapshot->serverCodecModeSupport, refreshedServerCodecModeSupport);
        }

        snapshot->serverCodecModeSupport = refreshedServerCodecModeSupport;
    }

    if (!refreshedAppVersion.isEmpty()) {
        snapshot->appVersion = refreshedAppVersion;
    }

    if (!refreshedGfeVersion.isEmpty()) {
        snapshot->gfeVersion = refreshedGfeVersion;
    }

    snapshot->currentGameId = NvHTTP::getCurrentGame(serverInfo);

    QWriteLocker lock(&computer->lock);
    computer->serverCodecModeSupport = snapshot->serverCodecModeSupport;
    computer->currentGameId = snapshot->currentGameId;

    if (!snapshot->appVersion.isEmpty()) {
        computer->appVersion = snapshot->appVersion;
    }

    if (!snapshot->gfeVersion.isEmpty()) {
        computer->gfeVersion = snapshot->gfeVersion;
    }
}

void prepareServerInformation(const HostConnectionInfoSnapshot& snapshot,
                              const QString& rtspSessionUrl,
                              PreparedServerInformation* prepared)
{
    LiInitializeServerInformation(&prepared->info);

    prepared->address = snapshot.address.toUtf8();
    prepared->appVersion = snapshot.appVersion.toUtf8();
    prepared->info.address = prepared->address.constData();
    prepared->info.serverInfoAppVersion = prepared->appVersion.constData();
    prepared->info.serverCodecModeSupport = snapshot.serverCodecModeSupport;

    if (!snapshot.gfeVersion.isEmpty()) {
        prepared->gfeVersion = snapshot.gfeVersion.toUtf8();
        prepared->info.serverInfoGfeVersion = prepared->gfeVersion.constData();
    }

    if (!rtspSessionUrl.isEmpty()) {
        prepared->rtspSessionUrl = rtspSessionUrl.toUtf8();
        prepared->info.rtspSessionUrl = prepared->rtspSessionUrl.constData();
    }
}

} // namespace

// Called in a non-main thread
bool Session::startConnectionAsync()
{
    m_ConnectionGeneration.fetch_add(1);

    bool enableGameOptimizations;
    if (m_Computer->isNvidiaServerSoftware) {
        // GFE will set all settings to 720p60 if it doesn't recognize
        // the chosen resolution. Avoid that by disabling SOPS when it
        // is not streaming a supported resolution.
        enableGameOptimizations = false;
        for (const NvDisplayMode &mode : std::as_const(m_Computer->displayModes)) {
            if (mode.width == m_StreamConfig.width &&
                    mode.height == m_StreamConfig.height) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Found host supported resolution: %dx%d",
                            mode.width, mode.height);
                enableGameOptimizations = m_Preferences->gameOptimizations;
                break;
            }
        }
    }
    else {
        // Always send SOPS to Sunshine because we may repurpose the
        // option to control whether the display mode is adjusted
        enableGameOptimizations = m_Preferences->gameOptimizations;
    }

    HostConnectionInfoSnapshot hostConnectionInfo = captureHostConnectionInfoSnapshot(m_Computer);

    QString rtspSessionUrl;

    // Resolve the HDR brightness profile for Foundation Sunshine. SDR white
    // is independent from the mastering-luminance tuple: the host needs it
    // even when peak/min/full-frame brightness uses host defaults or a manual
    // profile.
    float maxBrightness = 0, minBrightness = 0, maxAverageBrightness = 0;
    float detectedMaxBrightness = 0, detectedMinBrightness = 0;
    float detectedMaxAverageBrightness = 0, sdrWhiteBrightness = 0;
#ifdef Q_OS_WIN32
    if (m_StreamConfig.hdrMode != 0) {
        queryDisplayHdrBrightness(m_ClientDisplayName,
                                  detectedMaxBrightness,
                                  detectedMinBrightness,
                                  detectedMaxAverageBrightness,
                                  sdrWhiteBrightness);
    }
#endif
    switch (m_Preferences->hdrBrightnessMode) {
    case StreamingPreferences::HBM_MANUAL:
        maxBrightness = static_cast<float>(m_Preferences->hdrMaxBrightness);
        minBrightness = static_cast<float>(m_Preferences->hdrMinBrightness);
        maxAverageBrightness = static_cast<float>(m_Preferences->hdrMaxAverageBrightness);

        if (maxBrightness <= 0 || minBrightness < 0 ||
                maxAverageBrightness <= 0 || minBrightness > maxAverageBrightness ||
                maxAverageBrightness > maxBrightness) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Ignoring invalid manual HDR brightness profile: max=%.3f, min=%.6f, maxAverage=%.3f",
                        maxBrightness, minBrightness, maxAverageBrightness);
            maxBrightness = minBrightness = maxAverageBrightness = 0;
        }
        break;
    case StreamingPreferences::HBM_AUTO:
#ifdef Q_OS_WIN32
        maxBrightness = detectedMaxBrightness;
        minBrightness = detectedMinBrightness;
        maxAverageBrightness = detectedMaxAverageBrightness;
#endif
        break;
    case StreamingPreferences::HBM_HOST_DEFAULT:
    default:
        break;
    }

    // A mid-stream quality change replaces the preferred resolution/FPS for
    // the rest of this session, including the host display overrides.
    bool remoteResolution = m_Preferences->remoteResolution;
    bool remoteFps = m_Preferences->remoteFps;
    int originalStreamWidth = m_Preferences->width;
    int originalStreamHeight = m_Preferences->height;
    if (m_StreamQualityOverride) {
        if (m_StreamQualityOverride->width != m_Preferences->width ||
            m_StreamQualityOverride->height != m_Preferences->height) {
            remoteResolution = false;
        }
        if (m_StreamQualityOverride->fps != m_Preferences->fps) {
            remoteFps = false;
        }
        originalStreamWidth = m_StreamQualityOverride->width;
        originalStreamHeight = m_StreamQualityOverride->height;
    }

    try {
        NvHTTP http(m_Computer);
        http.setRequestControl(
            [this] { return m_RecoveryBudget.remainingMs(RecoveryBudget::nowMs()); },
            &m_ConnectionCancel);
        if (m_SuppressConnectionErrorDialog) {
            // Polling is stopped while streaming. A respawned host can have
            // lost its app state, so choose the retry verb from its fresh state.
            updateHostConnectionInfoFromServerInfo(
                http.getAuthenticatedServerInfo(NvHTTP::NVLL_NONE, true), m_Computer,
                &hostConnectionInfo, "reconnect");
        }
        if (hostConnectionInfo.currentGameId != 0 && hostConnectionInfo.currentGameId != m_App.id) {
            throw GfeHttpResponseException(409, "A different app is running on the host");
        }
        if (m_ExplicitRestartRecovery) {
            const auto apps = http.getAppList();
            const auto original =
                std::find_if(apps.cbegin(), apps.cend(), [this](const NvApp& app) {
                    return app.id == m_App.id &&
                           restartRecoveryAppEligible(app.name.toStdString(),
                                                      app.isAppCollectorGame, app.id, true);
                });
            if (original == apps.cend()) {
                throw GfeHttpResponseException(404,
                                               "The original Desktop app is no longer available");
            }
        }
        const bool resumingSession = hostConnectionInfo.currentGameId != 0;
        RemoteStreamConfig remoteStreamConfig(
            remoteResolution, m_Preferences->remoteResolutionWidth,
            m_Preferences->remoteResolutionHeight, remoteFps, m_Preferences->remoteFpsRate,
            originalStreamWidth, originalStreamHeight, maxBrightness, minBrightness,
            maxAverageBrightness, sdrWhiteBrightness);
        m_LastClientSdrWhiteNits = sdrWhiteBrightness;
        http.startApp(resumingSession ? "resume" : "launch",
                      m_Computer->isNvidiaServerSoftware,
                      m_App.id, &m_StreamConfig,
                      enableGameOptimizations,
                      m_Preferences->playAudioOnHost,
                      m_InputHandler->getAttachedGamepadMask(),
                      !m_Preferences->multiController,
                      rtspSessionUrl,
                      m_Preferences->screenCombinationMode,
                      m_LaunchUseVdd,
                      m_LaunchDisplayName,
                      remoteStreamConfig);
        m_RestartRecoveryEligible =
            restartRecoveryAppEligible(m_App.name.toStdString(), m_App.isAppCollectorGame, m_App.id,
                                       !http.serverCert().isNull() && http.httpsPort() != 0);
        logRestartRecoveryIneligibility();

        try {
            updateHostConnectionInfoFromServerInfo(http.getServerInfo(NvHTTP::NVLL_NONE, true),
                                                   m_Computer, &hostConnectionInfo,
                                                   resumingSession ? "resume" : "launch");
        } catch (const GfeHttpResponseException& e) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Failed to refresh server info after %s: %s",
                        resumingSession ? "resume" : "launch",
                        qPrintable(e.toQString()));
        } catch (const QtNetworkReplyException& e) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Failed to refresh server info after %s: %s",
                        resumingSession ? "resume" : "launch",
                        qPrintable(e.toQString()));
        }
    } catch (const GfeHttpResponseException& e) {
        logRestartRecoveryIneligibility();
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Connection launch failed: %s",
                    qPrintable(e.toQString()));
        if (m_ExplicitRestartRecovery && (e.getStatusCode() == 404 || e.getStatusCode() == 409)) {
            m_RestartRecoveryFailureText =
                e.getStatusCode() == 404
                    ? tr("The original Desktop app is no longer available on the host.")
                    : tr("A different app is running on the host. Desktop recovery was stopped.");
            m_LastTerminationErrorCode = ML_ERROR_HOST_RESTART;
            m_ConnectionCancel = true;
        }
        if (!m_SuppressConnectionErrorDialog && !m_ConnectionCancel) {
            emit displayLaunchError(tr("Host returned error: %1").arg(e.toQString()));
        }
        return false;
    } catch (const QtNetworkReplyException& e) {
        logRestartRecoveryIneligibility();
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Connection launch failed: %s",
                    qPrintable(e.toQString()));
        if (!m_SuppressConnectionErrorDialog && !m_ConnectionCancel) {
            emit displayLaunchError(e.toQString());
        }
        return false;
    } catch (const std::runtime_error& e) {
        logRestartRecoveryIneligibility();
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Invalid restart app list: %s", e.what());
        if (!m_SuppressConnectionErrorDialog && !m_ConnectionCancel) {
            emit displayLaunchError(tr("The host returned an invalid application list."));
        }
        return false;
    }

    PreparedServerInformation preparedHostInfo;
    prepareServerInformation(hostConnectionInfo, rtspSessionUrl, &preparedHostInfo);

    if (m_Preferences->packetSize != 0) {
        // Override default packet size and remote streaming detection
        // NB: Using STREAM_CFG_AUTO will cap our packet size at 1024 for remote hosts.
        m_StreamConfig.streamingRemotely = STREAM_CFG_LOCAL;
        m_StreamConfig.packetSize = m_Preferences->packetSize;
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Using custom packet size: %d bytes",
                    m_Preferences->packetSize);
    }
    else {
        // Use 1392 byte video packets by default
        m_StreamConfig.packetSize = 1392;

        // getActiveAddressReachability() does network I/O, so we only attempt to check
        // reachability if we've already contacted the PC successfully.
        switch (m_RecoveryBudget.active() ? NvComputer::RI_UNKNOWN
                                          : m_Computer->getActiveAddressReachability()) {
        case NvComputer::RI_LAN:
            // This address is on-link, so treat it as a local address
            // even if it's not in RFC 1918 space or it's an IPv6 address.
            m_StreamConfig.streamingRemotely = STREAM_CFG_LOCAL;
            break;
        case NvComputer::RI_VPN:
            // It looks like our route to this PC is over a VPN, so cap at 1024 bytes.
            // Treat it as remote even if the target address is in RFC 1918 address space.
            m_StreamConfig.streamingRemotely = STREAM_CFG_REMOTE;
            m_StreamConfig.packetSize = 1024;
            break;
        default:
            // If we don't have reachability info, let moonlight-common-c decide.
            m_StreamConfig.streamingRemotely = STREAM_CFG_AUTO;
            break;
        }
    }

    // If the user has chosen YUV444 without adjusting the bitrate but the host doesn't
    // support YUV444 streaming, use the default non-444 bitrate for the stream instead.
    // This should provide equivalent image quality for YUV420 as the stream would have
    // had if the host supported YUV444 (though obviously with 4:2:0 subsampling).
    // If the user has adjusted the bitrate from default, we'll assume they really wanted
    // that value and not second guess them.
    if (m_Preferences->enableYUV444 &&
        !(m_StreamConfig.supportedVideoFormats & VIDEO_FORMAT_MASK_YUV444) &&
        m_StreamConfig.bitrate == StreamingPreferences::getDefaultBitrate(m_StreamConfig.width,
                                                                          m_StreamConfig.height,
                                                                          m_StreamConfig.fps,
                                                                          true)) {
        m_StreamConfig.bitrate = StreamingPreferences::getDefaultBitrate(m_StreamConfig.width,
                                                                         m_StreamConfig.height,
                                                                         m_StreamConfig.fps,
                                                                         false);
    }

    prepareVideoCallbacksForConnection(&m_VideoCallbacks);

    if (!prepareConnectionAttemptControl()) {
        return false;
    }
    int err = LiStartConnection(&preparedHostInfo.info, &m_StreamConfig, &k_ConnCallbacks,
                                &m_VideoCallbacks, &m_AudioCallbacks,
                                NULL, 0, NULL, 0);
    if (err != 0) {
        // We already displayed an error dialog in the stage failure
        // listener.
        return false;
    }

    // The reconnect pump defers resolution reports and never touches this state
    // until the connection thread finishes.
    m_ResolutionMatch = {};
    // The host computes this per session from all of its preconditions
    m_ResolutionMatch.hostSupported =
        (LiGetHostFeatureFlags() & LI_FF_CLIENT_RESOLUTION_CHANGE) != 0;
    if (m_Preferences->resolutionMatchWindow && !m_ResolutionMatch.hostSupported) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Host does not allow client resolution changes; not matching the window size");
    }

    if (m_InputHandler != nullptr) {
        const int cursorResult =
            LiSetCursorMode(m_InputHandler->getLocalCursorMode());
        if (cursorResult != LI_CURSOR_MODE_OK &&
            cursorResult != LI_CURSOR_MODE_ERR_UNSUPPORTED) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Failed to set initial local cursor mode: %d",
                        cursorResult);
        }
    }

    {
        // Remember what this host said about PyroWave for the settings page.
        QString hostUuid, hostName;
        {
            QReadLocker locker(&m_Computer->lock);
            hostUuid = m_Computer->uuid;
            hostName = m_Computer->name;
        }
        const auto offer = PyrowaveVideoDecoder::hostOfferFromConnection(m_ActiveVideoFormat);
        PyrowaveHostStore::recordConnection(hostUuid, hostName, offer);

        // PyroWave was requested but the host negotiated another codec. Keep
        // streaming and say so once; the saved setting stays as it is.
        if (m_PyrowaveRequested && m_ActiveVideoFormat != VIDEO_FORMAT_PYROWAVE &&
            !m_PyrowaveFallbackNoticeShown) {
            m_PyrowaveFallbackNoticeShown = true;
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "PyroWave was not negotiated; streaming with format 0x%x",
                        m_ActiveVideoFormat);

            SDL_Event noticeEvent = {};
            noticeEvent.type = SDL_USEREVENT;
            noticeEvent.user.code = SDL_CODE_PYROWAVE_FALLBACK_NOTICE;
            noticeEvent.user.data1 = (void*)(intptr_t)m_ActiveVideoFormat;
            pushEventOrWarn(noticeEvent);
        }
    }

    emit connectionStarted();
    startSunshineAbr();
    startFileMappingUxProbe();
    startFileMappingSmokeProbe();
    if (m_Preferences->enableMicrophone) {
        // Use the deferred mic toggle mechanism instead of QueuedConnection to avoid
        // heap corruption when creating QAudioSource within nested event loops (processEvents).
        m_PendingMicToggle = true;
    }
    return true;
}

void Session::logRestartRecoveryIneligibility()
{
    if (!m_RestartRecoveryEligible && !m_RestartEligibilityLogged) {
        m_RestartEligibilityLogged = true;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Host restart recovery disabled: requires original Desktop, "
                    "non-collector, positive app ID and successful paired HTTPS launch");
    }
}

bool Session::prepareConnectionAttemptControl()
{
    // Transfer the remaining outage budget, never a fresh sixty seconds.
    // Preparation resets only the old attempt; recheck stop/deadline afterward
    // so cancellation at connection entry survives LiStartConnection().
    LiPrepareConnectionAttempt(
        m_RecoveryBudget.active()
            ? static_cast<uint32_t>(m_RecoveryBudget.remainingMs(RecoveryBudget::nowMs()))
            : UINT32_MAX);
    if (interruptConnectionAttemptIfStopped()) {
        return false;
    }
    LiSetHostRestartRecoveryEnabled(m_RestartRecoveryEligible);
    return true;
}

bool Session::interruptConnectionAttemptIfStopped()
{
    if (m_ConnectionCancel || m_ShouldExit ||
        m_RecoveryBudget.remainingMs(RecoveryBudget::nowMs()) <= 0) {
        LiInterruptConnection();
        return true;
    }
    return false;
}

void Session::processRecoveryStatus()
{
    if (m_ShouldExit || m_ConnectionCancel) {
        return;
    }
    if (m_RecoveryFrameReceived.exchange(false)) {
        m_ExplicitRestartRecovery = false;
        if (m_RecoveryShowToast) {
            showStreamingToast(tr("Reconnected"), 1500);
        }
    }
    if (m_RecoveryBudget.active() && m_RecoveryBudget.remainingMs(RecoveryBudget::nowMs()) <= 0) {
        m_ConnectionCancel = true;
        m_ConnectionInterrupted = false;
        m_RecoveryBudget.disarmFrames();
        LiInterruptConnection();
        displayTerminationError(m_ExplicitRestartRecovery ? ML_ERROR_HOST_RESTART
                                                          : m_LastTerminationErrorCode.load());
        SDL_Event event = {};
        event.type = SDL_QUIT;
        pushEventOrWarn(event);
    }
}

void Session::flushWindowEvents()
{
    // Pump events to ensure all pending OS events are posted
    SDL_PumpEvents();

    // Insert a barrier to discard any additional window events.
    // We don't use SDL_FlushEvent() here because it could cause
    // important events to be lost.
    m_FlushingWindowEventsRef++;

    // This event will cause us to set m_FlushingWindowEvents back to false.
    SDL_Event flushEvent = {};
    flushEvent.type = SDL_USEREVENT;
    flushEvent.user.code = SDL_CODE_FLUSH_WINDOW_EVENT_BARRIER;
    pushEventOrWarn(flushEvent);
}

void Session::setShouldExit(bool quitHostApp)
{
    // If the caller has explicitly asked us to quit the host app,
    // override whatever the preferences say and do it. If the
    // caller doesn't override to force quit, let the preferences
    // dictate what we do.
    if (quitHostApp) {
        m_Preferences->quitAppAfter = true;
    }

    m_ShouldExit = true;
    m_ConnectionCancel = true;
    m_RecoveryBudget.disarmFrames();
    stopSunshineAbr();
}

void Session::start()
{
    // Wait for any old session to finish cleanup
    s_ActiveSessionSemaphore.acquire();

    // We're now active
    s_ActiveSession = this;

#ifndef STEAM_LINK
    // Construct the clipboard sync helper process before the control receive
    // thread can possibly invoke clClipboardData(). Host frames are queued by
    // ClipboardHelperClient and flushed from the SDL loop. With sync disabled
    // (or nothing selected to sync) no helper runs and host frames are dropped.
    if (m_ClipboardHelper == nullptr && m_Preferences->clipboardSyncEnabled &&
        (m_Preferences->clipboardSyncText || m_Preferences->clipboardSyncImages ||
         m_Preferences->clipboardReceiveFiles || m_Preferences->clipboardDropFiles ||
         m_Preferences->clipboardSyncFiles)) {
        ClipboardIpc::SyncPolicy policy;
        policy.text = m_Preferences->clipboardSyncText;
        policy.images = m_Preferences->clipboardSyncImages;
        policy.fileOffers = m_Preferences->clipboardReceiveFiles;
        policy.files = m_Preferences->clipboardSyncFiles;
        m_ClipboardHelper = new ClipboardHelperClient(m_Computer, this);
        m_ClipboardHelper->setSyncPolicy(policy);
        connect(m_ClipboardHelper, &ClipboardHelperClient::transferEvent, this,
                [this](const ClipboardIpc::TransferEvent& event) {
                    if (event.id == QLatin1String(ClipboardIpc::COPIED_FILES_ID)) {
                        showCopiedFilesToast(event);
                    } else if (event.direction == ClipboardIpc::TransferDirection::Upload) {
                        updateTransferQueueFromEvent(event);
                        showFileUploadToast(event);
                    } else {
                        updateTransferQueueFromEvent(event);
                        showFileTransferToast(event);
                    }
                });
        connect(m_ClipboardHelper, &ClipboardHelperClient::helperLost, this,
                [this] { onClipboardHelperLost(); });
        connect(m_ClipboardHelper, &ClipboardHelperClient::clipboardFrameRejected, this,
                [this](int reason) {
                    // -2 is the host saying it has no clipboard channel. Saying so
                    // once is better than a paste that silently does nothing.
                    if (reason == -2) {
                        showStreamingToast(tr("This host does not support clipboard sync."), 4000);
                    }
                });
        m_ClipboardHelper->start();
    } else if (m_ClipboardHelper == nullptr) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "Clipboard sync disabled in settings");
    }
#endif

    bool enablePhysicalDualSenseHaptics = false;
    k_ConnCallbacks.ds5HapticsPcm = nullptr;
    k_ConnCallbacks.ds5HapticsIrV2 = nullptr;
    LiSetDs5HapticsStateCallback(nullptr);
    if (m_Preferences->dualSenseHapticsMode == StreamingPreferences::DSHM_PHYSICAL) {
#ifdef HAVE_PHYSICAL_DS5_HAPTICS
        enablePhysicalDualSenseHaptics = true;
        k_ConnCallbacks.ds5HapticsPcm = Session::clDs5HapticsPcm;
#if SDL_VERSION_ATLEAST(2, 0, 16)
        LiSetDs5HapticsStateCallback(Session::clDs5HapticsState);
#endif
        if (m_DualSenseHapticsRenderer == nullptr) {
            m_DualSenseHapticsRenderer =
                new DualSenseHapticsRenderer(DualSenseHapticsRenderer::Mode::Physical);
        }
#else
        emitLaunchWarning(tr("Physical DualSense haptics is only available on Windows in this build."));
#endif
    }
    else {
#ifdef Q_OS_MACOS
        if (m_DualSenseHapticsRenderer == nullptr) {
            m_DualSenseHapticsRenderer =
                new DualSenseHapticsRenderer(DualSenseHapticsRenderer::Mode::Emulated);
        }
#endif
        k_ConnCallbacks.ds5HapticsIrV2 = Session::clDs5HapticsIrV2;
    }

    // Initialize the gamepad code with the effective (post-preflight) capability.
    // NB: m_InputHandler must be initialized before starting the connection.
    m_InputHandler = new SdlInputHandler(*m_Preferences, m_StreamConfig.width,
                                         m_StreamConfig.height, enablePhysicalDualSenseHaptics);
    // Apply the saved speed here as well as when the overlay menu closes. The
    // menu path was the only caller, so a value chosen before the session
    // started sat in the preferences unread: the pointer moved at 100% until
    // someone opened and closed the menu once.
    m_InputHandler->setMouseSpeedScale(m_Preferences->mouseSpeedScale);
    setupStatsOverlayShortcuts();
    registerHostActionShortcuts();
    registerFileTransferShortcuts();
    updateDualSenseHapticsControllerTarget();

    // Kick off the async connection thread then return to the caller to pump the event loop
    auto thread = new AsyncConnectionStartThread(this);
    auto watchdog = new QTimer(this);
    QObject::connect(watchdog, &QTimer::timeout, this,
                     [this] { interruptConnectionAttemptIfStopped(); });
    QObject::connect(thread, &QThread::finished, watchdog, &QTimer::stop);
    QObject::connect(thread, &QThread::finished, watchdog, &QObject::deleteLater);
    watchdog->start(10);
    QObject::connect(thread, &QThread::finished, this, &Session::exec);
    QObject::connect(thread, &QThread::finished, thread, &QThread::deleteLater);
    thread->start();
}

void Session::interrupt()
{
    m_ShouldExit = true;
    m_ConnectionCancel = true;
    m_RecoveryBudget.disarmFrames();
    // Stop any connection in progress
    LiInterruptConnection();

    // Inject a quit event to our SDL event loop
    SDL_Event event;
    event.type = SDL_QUIT;
    event.quit.timestamp = SDL_GetTicks();
    pushEventOrWarn(event);
}

#ifdef Q_OS_WIN32
float Session::queryDisplaySdrWhiteNits(const QString& displayName, bool logFailures)
{
    if (displayName.isEmpty()) {
        return 0.0f;
    }

    UINT32 pathCount = 0;
    UINT32 modeCount = 0;
    LONG status = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS,
                                               &pathCount, &modeCount);
    if (status != ERROR_SUCCESS) {
        if (!logFailures) {
            return 0.0f;
        }
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "GetDisplayConfigBufferSizes() failed for SDR white query: %ld",
                    status);
        return 0.0f;
    }

    // The topology can change between sizing and querying. Retry once with
    // fresh buffer sizes if Windows reports an insufficient buffer.
    for (int attempt = 0; attempt < 2; attempt++) {
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
        UINT32 queriedPathCount = pathCount;
        UINT32 queriedModeCount = modeCount;
        status = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS,
                                    &queriedPathCount, paths.data(),
                                    &queriedModeCount, modes.data(), nullptr);
        if (status == ERROR_INSUFFICIENT_BUFFER) {
            status = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS,
                                                  &pathCount, &modeCount);
            if (status == ERROR_SUCCESS) {
                continue;
            }
        }
        if (status != ERROR_SUCCESS) {
            if (!logFailures) {
                return 0.0f;
            }
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "QueryDisplayConfig() failed for SDR white query: %ld",
                        status);
            return 0.0f;
        }

        paths.resize(queriedPathCount);
        for (const DISPLAYCONFIG_PATH_INFO& path : paths) {
            DISPLAYCONFIG_SOURCE_DEVICE_NAME sourceName = {};
            sourceName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
            sourceName.header.size = sizeof(sourceName);
            sourceName.header.adapterId = path.sourceInfo.adapterId;
            sourceName.header.id = path.sourceInfo.id;
            if (DisplayConfigGetDeviceInfo(&sourceName.header) != ERROR_SUCCESS ||
                    displayName.compare(QString::fromWCharArray(sourceName.viewGdiDeviceName),
                                        Qt::CaseInsensitive) != 0) {
                continue;
            }

            DISPLAYCONFIG_SDR_WHITE_LEVEL whiteLevel = {};
            whiteLevel.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
            whiteLevel.header.size = sizeof(whiteLevel);
            whiteLevel.header.adapterId = path.targetInfo.adapterId;
            whiteLevel.header.id = path.targetInfo.id;
            status = DisplayConfigGetDeviceInfo(&whiteLevel.header);
            if (status != ERROR_SUCCESS) {
                if (!logFailures) {
                    return 0.0f;
                }
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "DisplayConfigGetDeviceInfo(SDR_WHITE_LEVEL) failed for %s: %ld",
                            qPrintable(displayName), status);
                return 0.0f;
            }

            // Windows stores this as a fixed-point multiplier where 1000 is
            // the standard 80-nit SDR white level.
            const float nits = static_cast<float>(whiteLevel.SDRWhiteLevel) * 80.0f / 1000.0f;
            if (nits < 50.0f || nits > 1000.0f) {
                if (!logFailures) {
                    return 0.0f;
                }
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "Ignoring out-of-range SDR white level for %s: %.1f nits",
                            qPrintable(displayName), nits);
                return 0.0f;
            }
            return nits;
        }

        if (logFailures) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Unable to map display %s to an active DisplayConfig path",
                        qPrintable(displayName));
        }
        return 0.0f;
    }

    return 0.0f;
}

void Session::queryDisplayHdrBrightness(const QString& preferredDisplayName,
                                        float& maxNits, float& minNits,
                                        float& maxFullNits, float& sdrWhiteNits)
{
    using Microsoft::WRL::ComPtr;

    maxNits = 0;
    minNits = 0;
    maxFullNits = 0;
    sdrWhiteNits = 0;

    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&factory))) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Failed to create DXGI factory for brightness query");
        return;
    }

    struct DisplayBrightness {
        QString name;
        float maxNits = 0;
        float minNits = 0;
        float maxFullNits = 0;
        bool hdr = false;

        bool isValid() const { return !name.isEmpty(); }
    } preferred, firstHdr, firstDisplay;

    // Prefer the display that owns the launch UI. If it cannot be matched,
    // retain the previous behavior of selecting the first HDR display.
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT adapterIdx = 0; SUCCEEDED(factory->EnumAdapters1(adapterIdx, &adapter)); adapterIdx++) {
        ComPtr<IDXGIOutput> output;
        for (UINT outputIdx = 0; SUCCEEDED(adapter->EnumOutputs(outputIdx, &output)); outputIdx++) {
            ComPtr<IDXGIOutput6> output6;
            if (SUCCEEDED(output->QueryInterface(__uuidof(IDXGIOutput6), (void**)&output6))) {
                DXGI_OUTPUT_DESC1 desc1;
                if (SUCCEEDED(output6->GetDesc1(&desc1))) {
                    DisplayBrightness candidate;
                    candidate.name = QString::fromWCharArray(desc1.DeviceName);
                    candidate.maxNits = desc1.MaxLuminance;
                    candidate.minNits = desc1.MinLuminance;
                    candidate.maxFullNits = desc1.MaxFullFrameLuminance;
                    candidate.hdr = desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;

                    if (!firstDisplay.isValid()) {
                        firstDisplay = candidate;
                    }
                    if (candidate.hdr && !firstHdr.isValid()) {
                        firstHdr = candidate;
                    }
                    if (!preferredDisplayName.isEmpty() &&
                            candidate.name.compare(preferredDisplayName,
                                                   Qt::CaseInsensitive) == 0) {
                        preferred = candidate;
                    }
                }
            }
            output.Reset();
        }
        adapter.Reset();
    }

    const DisplayBrightness selected = preferred.isValid() ? preferred :
                                       (firstHdr.isValid() ? firstHdr : firstDisplay);
    if (selected.isValid()) {
        maxNits = selected.maxNits;
        minNits = selected.minNits;
        maxFullNits = selected.maxFullNits;
        sdrWhiteNits = queryDisplaySdrWhiteNits(selected.name);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Client display brightness (%s): max=%.1f nits, min=%.4f nits, maxFull=%.1f nits, SDR white=%.1f nits (HDR: %s)",
                    qPrintable(selected.name), maxNits, minNits, maxFullNits,
                    sdrWhiteNits, selected.hdr ? "yes" : "no");
    } else {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "No display brightness information available");
    }
}
#endif

// 加载页退场淡幕的时长上限，比 StreamSegue.qml 里那条 340ms 动画留一点余量。
// 两边要一起改。
static const int k_StreamEnterVeilMs = 380;

// 等全屏切换完成的兜底超时。macOS 的全屏动画约 0.5~0.7s，取个宽松上限；
// 万一平台不发 SIZE_CHANGED，也不能让界面窗口一直留着。
static const Uint32 k_FullScreenEntryTimeoutMs = 1200;

void Session::exec()
{
    if (!m_AsyncConnectionSuccess && m_ConnectionInterrupted && !m_ShouldExit &&
        !m_ConnectionCancel) {
        m_AsyncConnectionSuccess = tryReconnect();
        if (!m_AsyncConnectionSuccess && !m_ShouldExit) {
            displayTerminationError(m_LastTerminationErrorCode);
        }
    }

    // If the connection failed, clean up and abort the connection.
    if (!m_AsyncConnectionSuccess) {
        if (m_ClipboardHelper != nullptr) {
            stopClipboardHelper();
        }
        if (m_DualSenseHapticsRenderer != nullptr) {
            m_DualSenseHapticsRenderer->setControllerTarget(-1);
        }
        stopControllerRumbleAtConnectionBoundary(m_InputHandler);
        delete m_InputHandler;
        m_InputHandler = nullptr;
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        QThreadPool::globalInstance()->start(new DeferredSessionCleanupTask(this));
        // Release the forwarded USB device with the stream, not with the Session.
        teardownUsbTunnel();
        return;
    }

    if (m_ClipboardHelper != nullptr) {
        m_ClipboardHelper->updateHostContext();
    }

    // Pump the Qt event loop one last time before we create our SDL window
    // This is sometimes necessary for the QML code to process any signals
    // we've emitted from the async connection thread.
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
    QCoreApplication::sendPostedEvents();

    int x, y, width, height;
    getWindowDimensions(x, y, width, height);
    m_WindowedBounds = QRect(x, y, width, height);

    // 全屏会话：让串流窗口从 Qt 界面窗口所在的位置和尺寸起步。
    //
    // getWindowDimensions() 给的是「屏幕居中 + 串流分辨率」，那是退出全屏之后
    // 该有的窗口大小，但拿它当全屏动画的起点就不对了 —— 系统会从一个和刚才那个
    // 界面窗口毫无关系的矩形开始放大，看起来像凭空弹出一个空窗口再被撑大。
    // 用界面窗口自己的 frame 起步，动画读起来就是「刚才那个窗口变成了全屏」。
    //
    // Only initial creation uses the GUI frame. Live mode changes restore
    // the remembered streaming window's windowed bounds.
    if (m_IsFullScreen && m_QtWindow != nullptr) {
        const QRect creationGeometry = qtWindowCreationGeometryForSdl(m_QtWindow);
        if (creationGeometry.isValid()) {
            x = creationGeometry.x();
            y = creationGeometry.y();
            width = creationGeometry.width();
            height = creationGeometry.height();
        }
    }

    // 让加载页的退场动画真正跑完，再去创建串流窗口。
    //
    // connectionStarted 和 exec() 是同一批投递到主线程的信号，所以那个 340ms 的
    // 淡幕动画实际上拿不到任何主循环时间 —— 幕从来没黑下来过，SDL 窗口就直接盖在
    // 加载页上，观感是硬切。这里主动把主循环喂满一段时间让它跑完。
    //
    // 必须在这儿做完：exec() 往下就进 SDL 事件循环了，那之后 Qt 的定时器和队列信号
    // 只在串流覆盖层可见时才会被 pump，QML 侧再也等不到机会。
    if (m_QtWindow != nullptr) {
        QElapsedTimer veilTimer;
        veilTimer.start();
        while (veilTimer.elapsed() < k_StreamEnterVeilMs) {
            QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
            SDL_Delay(4);
        }
    }

#ifdef STEAM_LINK
    // We need a little delay before creating the window or we will trigger some kind
    // of graphics driver bug on Steam Link that causes a jagged overlay to appear in
    // the top right corner randomly.
    SDL_Delay(500);
#endif

    // Request at least 8 bits per color for GL
    SDL_GL_SetAttribute(SDL_GL_RED_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 8);

    // Disable depth and stencil buffers
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 0);

    // We always want a resizable window with High DPI enabled
    Uint32 defaultWindowFlags = SDL_WINDOW_ALLOW_HIGHDPI | SDL_WINDOW_RESIZABLE;

    // If we're starting in windowed mode and the Moonlight GUI is maximized or
    // minimized, match that with the streaming window.
    if (!m_IsFullScreen && m_QtWindow != nullptr) {
#if QT_VERSION >= QT_VERSION_CHECK(5, 10, 0)
        // Qt 5.10+ can propagate multiple states together
        if (m_QtWindow->windowStates() & Qt::WindowMaximized) {
            defaultWindowFlags |= SDL_WINDOW_MAXIMIZED;
        }
        if (m_QtWindow->windowStates() & Qt::WindowMinimized) {
            defaultWindowFlags |= SDL_WINDOW_MINIMIZED;
        }
#else
        // Qt 5.9 only supports a single state at a time
        if (m_QtWindow->windowState() == Qt::WindowMaximized) {
            defaultWindowFlags |= SDL_WINDOW_MAXIMIZED;
        }
        else if (m_QtWindow->windowState() == Qt::WindowMinimized) {
            defaultWindowFlags |= SDL_WINDOW_MINIMIZED;
        }
#endif
    }

    // We use only the computer name on macOS to match Apple conventions where the
    // app name is featured in the menu bar and the document name is in the title bar.
#ifdef Q_OS_DARWIN
    const QString windowTitle = m_Computer->name;
#else
    const QString windowTitle = m_Computer->name + " - Moonlight";
#endif
    const std::string windowName = windowTitle.toStdString();

    bool attemptedQtWaylandWindow = false;
#ifdef HAS_QT_SDL_WAYLAND_BRIDGE
    if (WaylandQtSdlBridge::isNativeWayland() &&
        strcmp(SDL_GetCurrentVideoDriver(), "wayland") == 0) {
        attemptedQtWaylandWindow = true;
        const Qt::WindowStates initialStates =
            m_QtWindow != nullptr ? m_QtWindow->windowStates() : Qt::WindowNoState;
        m_WaylandStreamWindow = WaylandQtSdlBridge::createStreamWindow(
            windowTitle, QRect(x, y, width, height),
            m_QtWindow != nullptr ? m_QtWindow->screen() : nullptr, initialStates, m_IsFullScreen);
        m_Window = WaylandQtSdlBridge::wrapStreamWindow(m_WaylandStreamWindow);
    } else
#endif
    {
        m_Window = SDL_CreateWindow(windowName.c_str(), x, y, width, height,
                                    defaultWindowFlags | StreamUtils::getPlatformWindowFlags());
        if (!m_Window) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "SDL_CreateWindow() failed with platform flags: %s", SDL_GetError());

            m_Window =
                SDL_CreateWindow(windowName.c_str(), x, y, width, height, defaultWindowFlags);
        }
    }

    if (!m_Window) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "%s failed: %s",
                     attemptedQtWaylandWindow ? "Wrapping the Qt Wayland stream surface"
                                              : "SDL_CreateWindow()",
                     SDL_GetError());

        delete m_WaylandStreamWindow;
        m_WaylandStreamWindow = nullptr;
        if (m_ClipboardHelper != nullptr) {
            stopClipboardHelper();
        }
        if (m_DualSenseHapticsRenderer != nullptr) {
            m_DualSenseHapticsRenderer->setControllerTarget(-1);
        }
        stopControllerRumbleAtConnectionBoundary(m_InputHandler);
        delete m_InputHandler;
        m_InputHandler = nullptr;
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        QThreadPool::globalInstance()->start(new DeferredSessionCleanupTask(this));
        return;
    }

    m_InputHandler->setWindow(m_Window);
#ifdef HAS_QT_SDL_WAYLAND_BRIDGE
    syncWaylandSdlWindowState();
#endif

    QSvgRenderer svgIconRenderer(QString(":/res/moonlight.svg"));
    QImage svgImage(ICON_SIZE, ICON_SIZE, QImage::Format_RGBA8888);
    svgImage.fill(0);

    QPainter svgPainter(&svgImage);
    svgIconRenderer.render(&svgPainter);
    SDL_Surface* iconSurface = SDL_CreateRGBSurfaceWithFormatFrom((void*)svgImage.constBits(),
                                                                  svgImage.width(),
                                                                  svgImage.height(),
                                                                  32,
                                                                  4 * svgImage.width(),
                                                                  SDL_PIXELFORMAT_RGBA32);
#ifndef Q_OS_DARWIN
    // Other platforms seem to preserve our Qt icon when creating a new window.
    if (iconSurface != nullptr) {
        // This must be called before entering full-screen mode on Windows
        // or our icon will not persist when toggling to windowed mode
        SDL_SetWindowIcon(m_Window, iconSurface);
    }
#endif

    // Update the window display mode based on our current monitor
    // for if/when we enter full-screen mode.
    updateOptimalWindowDisplayMode();

    // Enter full screen if requested
    bool awaitingFullScreenEntry = false;
    if (m_IsFullScreen && m_WaylandStreamWindow == nullptr) {
        if (SDL_SetWindowFullscreen(m_Window, m_FullScreenFlag) == 0) {
            awaitingFullScreenEntry = true;
        }
        else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "SDL_SetWindowFullscreen() failed: %s",
                        SDL_GetError());
        }
    }

    scheduleInitialWindowResolutionMatch(awaitingFullScreenEntry);

    // 串流窗口就位之后才隐藏界面窗口。
    //
    // 以前这件事在 QML 的退场动画末尾做（hideForStreaming），时机太早：macOS 上
    // 全屏窗口会切进一个新的 Space，界面窗口一旦提前藏掉，旧 Space 在整个切换动画
    // 期间露出来的就是桌面。留着它（上面盖着那层已经全黑的幕）观感是连续的。
    //
    // 但也不能在这儿就藏：SDL_SetWindowFullscreen() 在 macOS 上是异步的，它在 Cocoa
    // 的 toggleFullScreen: 动画一开始就返回，那会儿旧 Space 还在往外滑。所以这里只
    // 登记一个截止时间，真正的隐藏交给事件循环 —— 收到 SIZE_CHANGED（Cocoa 在全屏
    // 切换结束后才发）就藏，收不到就等超时兜底。
    //
    // 由 C++ 来做是因为 QML 等不到通知：往下就进 SDL 事件循环了，那之后 Qt 的队列
    // 信号和定时器只在串流覆盖层可见时才会被 pump。
    Uint32 qtWindowHideDeadline = 0;
    if (m_QtWindow != nullptr) {
        if (awaitingFullScreenEntry) {
            qtWindowHideDeadline = SDL_GetTicks() + k_FullScreenEntryTimeoutMs;
        }
        else {
            // 没有全屏切换要等：窗口化会话，或者上面那次请求失败了。
            // 失败也照样藏 —— 界面窗口在串流期间没有任何作用，留着它只会把一张
            // 停在加载页的窗口压在串流窗口后面。
            m_QtWindow->setVisible(false);
        }
    }

    bool needsFirstEnterCapture = false;
    bool needsPostDecoderCreationCapture = false;

    // Avoid capturing the mouse initially for windowed relative mode.
    // We still capture in windowed absolute mode because it doesn't
    // constrain the motion of the cursor. This allows the user to
    // easily reposition or resize the window.
    if (m_IsFullScreen || m_Preferences->absoluteMouseMode) {
        // HACK: For Wayland, we wait until we get the first SDL_WINDOWEVENT_ENTER
        // event where it seems to work consistently on GNOME. For other platforms,
        // especially where SDL may call SDL_RecreateWindow(), we must only capture
        // after the decoder is created.
        if (strcmp(SDL_GetCurrentVideoDriver(), "wayland") == 0) {
            // Native Wayland: Capture on SDL_WINDOWEVENT_ENTER
            needsFirstEnterCapture = true;
        }
        else {
            // X11/XWayland: Capture after decoder creation
            needsPostDecoderCreationCapture = true;
        }
    }

    // Disable the screen saver if requested
    if (m_Preferences->keepAwake) {
        SDL_DisableScreenSaver();
    }

    // Hide Qt's fake mouse cursor on EGLFS systems
    if (QGuiApplication::platformName() == "eglfs") {
        QGuiApplication::setOverrideCursor(QCursor(Qt::BlankCursor));
    }

    // Set timer resolution to 1 ms on Windows for greater
    // sleep precision and more accurate callback timing.
    SDL_SetHint(SDL_HINT_TIMER_RESOLUTION, "1");

    int currentDisplayIndex =
        m_WaylandStreamWindow != nullptr ? -1 : SDL_GetWindowDisplayIndex(m_Window);

    // Now that we're about to stream, any SDL_QUIT event is expected
    // unless it comes from the connection termination callback where
    // (m_UnexpectedTermination is set back to true).
    m_UnexpectedTermination = false;

    // Follow the stream's stats for the session summary (and CSV, if enabled)
    startSessionStatsRecorder();

    // Start rich presence to indicate we're in game
    RichPresenceManager presence(*m_Preferences, m_App.name);

    // Toggle the stats overlay if requested by the user
    m_OverlayManager.setOverlayState(Overlay::OverlayDebug, m_Preferences->showPerformanceOverlay);

    // Initialize mouse state for menu
    m_WasCapturedBeforeMenu = false;

    // Create Qt-based overlay menu panel (rendered by OS compositor, not D3D11)
    const OverlayWindowMode overlayWindowMode = m_WaylandStreamWindow != nullptr
                                                    ? OverlayWindowMode::WaylandSubsurface
                                                    : OverlayWindowMode::Detached;
    m_MenuPanel = new OverlayMenuPanel(m_WaylandStreamWindow, overlayWindowMode);
    m_MenuButton = nullptr;
    m_Toast = new OverlayToast(m_WaylandStreamWindow, overlayWindowMode);
    createStatsOverlay(overlayWindowMode);
    setupSessionStatsMenu();
#ifdef MOONLIGHT_ENABLE_FUNCTION_TESTS
    // Developer-only harness: Session supplies integration callbacks while
    // the test class owns the panel, picker, replay scheduler, and cleanup.
    m_StylusReplayTest = std::make_unique<StylusReplayTest>(
            m_Window,
            [this](const QString& message, int durationMs) {
                showStreamingToast(message, durationMs);
            },
            [this]() {
                restoreCaptureAfterStylusReplayPanel();
            });
#endif
    m_MenuPanel->setActionCallback([this](OverlayMenuPanel::MenuAction action) {
        dispatchQtMenuAction(action);
    });
    auto menuStateTimer = new QTimer(m_MenuPanel);
    menuStateTimer->setInterval(250);
    QObject::connect(menuStateTimer, &QTimer::timeout, m_MenuPanel, [this] {
        if (m_MenuPanel->isMenuVisible()) {
            updateLiveMenuState();
            updateConnectionMenuInfo();
            updateStreamConfigurationMenuState();
        }
    });
    menuStateTimer->start();
    m_MenuPanel->setShortcutProfileCallback(
        [this](const ShortcutProfile& profile) { m_InputHandler->reloadShortcuts(profile); });
    m_MenuPanel->setRemoteUsbDeviceCallback([this](const QString& deviceId) {
        startRemoteUsb(deviceId);
    });
    m_MenuPanel->setRemoteUsbReleaseCallback([this] {
        stopRemoteUsb();
    });
    m_MenuPanel->setBitrateChangeCallback([this](int bitrateKbps) {
        // Manual adjustment takes over from the settings page auto-recompute.
        m_Preferences->autoAdjustBitrate = false;
        m_Preferences->bitrateKbps = bitrateKbps;
        m_Preferences->save();
        // Applied asynchronously; the toast confirms the value the host
        // actually accepted (see startRuntimeBitrateWorker()).
        requestRuntimeBitrateChange(bitrateKbps);
    });
    m_MenuPanel->setPayloadActionCallback(
        [this](OverlayMenuPanel::MenuAction action, const QString& payload) {
            dispatchQtMenuPayloadAction(action, payload);
        });
    m_HostCommandRunner = new HostCommandRunner(this);
    m_MenuPanel->setStreamQualityCallback(
        [this](const OverlayMenuPanel::StreamQualityRequest& request) {
            requestStreamQualityChange(request);
        });
    m_MenuPanel->setStreamConfigurationCallback(
        [this](const OverlayMenuPanel::StreamConfigurationRequest& request) {
            requestStreamConfigurationChange(request);
        });
    updateRemoteUsbMenuState();
    m_MenuPanel->setCloseCallback([this]() {
        // Record close timestamp for edge-trigger debounce
        m_MenuCloseTicks = SDL_GetTicks();

        if (m_PendingMenuDetached) {
            m_MenuDetached = *m_PendingMenuDetached;
            m_PendingMenuDetached.reset();
            m_MenuPanel->setDetached(m_MenuDetached);
            m_MenuPanel->updateMenuAttachmentState(m_MenuDetached);
            if (!m_MenuDetached) {
                OverlayMenuSettings().resetDraggedPosition();
            }
        }
        if (m_PendingStatsOverlayDetached) {
            if (m_StatsOverlay) {
                m_StatsOverlay->setDetached(*m_PendingStatsOverlayDetached);
            }
            m_PendingStatsOverlayDetached.reset();
        }

        // Restore mouse capture after menu closes
        // Note: for actions that change window state (fullscreen, minimize),
        // we defer capture restoration to after the action completes.
        // See dispatchQtMenuAction() for those cases.
        finishOverlayMenuInput();

        syncQtOverlayWindowsWithSdlWindowState();

        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Qt overlay menu closed, capture %s",
                    m_DeferCaptureRestore ? "deferred" : "restored");
    });

    // Keep a hidden button ready so placement can switch during a stream
    // without creating a window from inside an input callback.
#ifdef Q_OS_DARWIN
    m_MacQtEventPumpInputGuard =
            std::make_unique<MacQtEventPumpInputGuard>(m_Window);
#endif
    m_MenuButton = new OverlayMenuButton(m_WaylandStreamWindow, overlayWindowMode);
#if defined(Q_OS_WIN32) || defined(Q_OS_DARWIN) || \
        defined(HAVE_LINUX_DISPLAY_EVENT_MONITOR)
    m_MenuButton->setEventWakeCallback([]() {
        SDL_Event wakeEvent = {};
        wakeEvent.type = SDL_USEREVENT;
        wakeEvent.user.code = SDL_CODE_PROCESS_QT_OVERLAY_EVENTS;
        pushEventOrWarn(wakeEvent);
    });
#endif
    m_MenuButton->setClickCallback([this](const QPoint& globalPosition) {
        showQtOverlayMenu(globalPosition);
        if (m_MenuPanel && m_MenuPanel->isMenuVisible()) {
            m_MenuPanel->ignoreOpeningClickAt(m_MenuDetached ? QCursor::pos() : globalPosition);
        }
    });

    reloadOverlayMenuOptions();
    setupOverlayMenuShortcut();
    if (m_OverlayMenuOptions.buttonEnabled) {
        // Show button at initial position
        const QRect parentRect = qtOverlayParentGeometry();
        if (parentRect.isValid()) {
            m_MenuButton->showButton(parentRect.x(), parentRect.y(),
                                     parentRect.width(), parentRect.height());
        }
    }

    // Switch to async logging mode when we enter the SDL loop
    StreamUtils::enterAsyncLoggingMode();

    // Hijack this thread to be the SDL main thread. Pump Qt periodically only
    // while transient streaming UI is active; clipboard sync runs in a helper
    // process with its own Qt event loop and is serviced via pipe polling below.
    constexpr Uint32 QT_UI_EVENT_PUMP_INTERVAL_MS = 10;
    Uint32 lastQtEventPumpTicks = 0;
    auto qtUiNeedsEventProcessing = [this]() {
        // The floating button remains visible for the entire stream. Treating
        // visibility as active Qt work forces this SDL loop to wake and drain
        // all Qt events every 10 ms even while the button is idle, which can
        // delay input and video processing.
        // Remote USB 转发的 queued 工作投递在本线程（helper spawn 的
        // worker-finished lambda、tunnel 状态通知、helper stderr 排水），
        // 而本循环已取代 app.exec()、只在返回 true 时泵事件：转发存续期间
        // 必须保持泵转，否则 helper 无法启动、日志会写满 stderr 管道把
        // moonlight-usbd 卡死、tunnel 的 forwarding/finished 通知也收不到。
        // 隧道的数据面跑在自己的 IO 线程（usbforwardingtunnel.cpp），不依赖
        // 本泵——1000Hz 鼠标的 URB 洪流不再与输入处理争抢本线程。
        // Qt owns the native Wayland toplevel and must continuously process
        // configure, input, and close events for the surface imported by SDL.
        // The transfer window is a plain QWidget: it only repaints and only
        // sees mouse clicks while this loop pumps Qt. Without the entry below
        // it would show up during a stream and then ignore every click, which
        // looks exactly like a hang.
        return m_WaylandStreamWindow != nullptr ||
               (m_TransferWindow && m_TransferWindow->isVisible()) ||
               (m_MenuPanel && m_MenuPanel->needsEventProcessing()) ||
               (m_MenuButton && m_MenuButton->needsEventProcessing()) ||
               (m_HostCommandRunner && m_HostCommandRunner->isBusy()) ||
               (m_Toast && m_Toast->needsEventProcessing()) ||
               (m_StatsOverlay && m_StatsOverlay->needsEventProcessing()) ||
               m_UsbCapabilityPending || m_UsbLocalServer != nullptr || m_UsbTunnel != nullptr ||
#ifdef MOONLIGHT_ENABLE_FUNCTION_TESTS
               (m_StylusReplayTest && m_StylusReplayTest->isPanelVisible());
#else
               false;
#endif
    };
    auto processQtEventsDuringStream = [this, &lastQtEventPumpTicks,
                                        &qtUiNeedsEventProcessing](bool force = false) {
        if (!qtUiNeedsEventProcessing()) {
            return;
        }

        const Uint32 now = SDL_GetTicks();
        if (!force && now - lastQtEventPumpTicks < QT_UI_EVENT_PUMP_INTERVAL_MS) {
            return;
        }
        lastQtEventPumpTicks = now;
        if (m_MenuButton) {
            // Clear before processing so an update requested from inside a Qt
            // handler remains pending and schedules a second pass.
            m_MenuButton->beginEventProcessing();
        }
        if (m_Toast) {
            m_Toast->beginEventProcessing();
        }
        processQtOverlayEvents();
        if (m_MenuButton) {
            m_MenuButton->finishEventProcessing();
        }
    };

    auto processClipboardHelperMessages = [this]() {
        if (m_ClipboardHelper != nullptr) {
            m_ClipboardHelper->processPendingMessages();
        }
    };

    constexpr Uint32 ABR_FEEDBACK_INTERVAL_MS = 3000;
    auto processSunshineAbrFeedback = [this]() {
        if (!m_AbrRuntime->canSendFeedback()) {
            return;
        }

        const Uint32 now = SDL_GetTicks();
        if (now - m_LastAbrFeedbackTicks >= ABR_FEEDBACK_INTERVAL_MS) {
            m_LastAbrFeedbackTicks = now;
            sendSunshineAbrFeedback();
        }
    };

#ifdef Q_OS_WIN32
    constexpr Uint32 SDR_WHITE_CHECK_INTERVAL_MS = 1000;
    Uint32 lastSdrWhiteCheckTicks = 0;
    auto processClientSdrWhiteUpdate = [this, &lastSdrWhiteCheckTicks]() {
        if (m_StreamConfig.hdrMode == 0 ||
                (LiGetHostFeatureFlags() & LI_FF_DYNAMIC_SDR_WHITE) == 0) {
            return;
        }

        const Uint32 now = SDL_GetTicks();
        if (now - lastSdrWhiteCheckTicks < SDR_WHITE_CHECK_INTERVAL_MS) {
            return;
        }
        lastSdrWhiteCheckTicks = now;

        const int displayIndex = SDL_GetWindowDisplayIndex(m_Window);
        QScreen* clientScreen = qtScreenForSdlDisplay(
            displayIndex, SdlDisplayMatchPolicy::ExactOnly);
        if (clientScreen == nullptr || clientScreen->name().isEmpty()) {
            return;
        }

        // SDL exposes a friendly monitor name on Windows, while DisplayConfig
        // source paths use the GDI device name (for example, \\.\DISPLAY1).
        // QScreen::name() is the latter, so resolve the SDL display first.
        const float nits = queryDisplaySdrWhiteNits(clientScreen->name(), false);
        if (nits < 50.0f || qAbs(nits - m_LastClientSdrWhiteNits) < 0.5f) {
            return;
        }

        const int result = LiSendClientSdrWhiteNits(nits);
        if (result == LI_DYNAMIC_SDR_WHITE_OK) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Updated host client SDR white level: %.1f nits", nits);
            m_LastClientSdrWhiteNits = nits;
        }
        else if (result != LI_DYNAMIC_SDR_WHITE_ERR_UNSUPPORTED) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Failed to update host client SDR white level: %d", result);
        }
    };
#endif

    // 见上面 qtWindowHideDeadline 处的注释：串流窗口真的落定了（或者等超时了）
    // 再把界面窗口藏掉。
    auto hideGuiWindowWhenSettled = [&](bool settled) {
        if (qtWindowHideDeadline == 0 || m_QtWindow == nullptr) {
            return;
        }
        if (settled || SDL_TICKS_PASSED(SDL_GetTicks(), qtWindowHideDeadline)) {
            m_QtWindow->setVisible(false);
            qtWindowHideDeadline = 0;
        }
    };

    HangWatchdog::SdlScope hangWatchdogLoop;
    SDL_Event event;
    for (;;) {
        HangWatchdog::sdlHeartbeat();
        processRecoveryStatus();
        hideGuiWindowWhenSettled(false);
        processSunshineAbrFeedback();
        if (m_StatsOverlay) {
            m_StatsOverlay->tick();
        }
        updateOverlayMenuEdgeTrigger();
        processLiveResolutionTransaction();
        processWindowResolutionMatch();
#ifdef Q_OS_WIN32
        processClientSdrWhiteUpdate();
#endif
        processFileMappingUxProbeResult();
        processFileMappingMountResult();
        processClipboardHelperMessages();
#ifdef MOONLIGHT_ENABLE_FUNCTION_TESTS
        if (m_StylusReplayTest) {
            m_StylusReplayTest->process();
        }
#endif

#if SDL_VERSION_ATLEAST(2, 0, 18) && !defined(STEAM_LINK)
        // SDL 2.0.18 has a proper wait event implementation that uses platform
        // support to block on events rather than polling on Windows, macOS, X11,
        // and Wayland. It will fall back to 1 ms polling if a joystick is
        // connected, so we don't use it for STEAM_LINK to ensure we only poll
        // every 10 ms.
        //
        // NB: This behavior was introduced in SDL 2.0.16, but had a few critical
        // issues that could cause indefinite timeouts, delayed joystick detection,
        // and other problems.
        int waitTimeoutMs =
            (m_ClipboardHelper != nullptr && m_ClipboardHelper->isRunning()) ? 100 : 1000;
        if (m_RecoveryBudget.active()) {
            waitTimeoutMs =
                qMin(waitTimeoutMs, qMax(m_RecoveryBudget.remainingMs(RecoveryBudget::nowMs()), 1));
        }
        if (qtUiNeedsEventProcessing()) {
            waitTimeoutMs = qMin(waitTimeoutMs, static_cast<int>(QT_UI_EVENT_PUMP_INTERVAL_MS));
        }
        if (const int toastDelayMs = m_Toast ? m_Toast->nextEventDelayMs() : -1;
            toastDelayMs >= 0) {
            // Avoid relying on platform-specific zero-timeout behavior. Once
            // due, a 1 ms wake is sufficient and prevents a busy loop if the
            // native dispatcher needs one more turn to deliver the update.
            waitTimeoutMs = qMin(waitTimeoutMs, qMax(toastDelayMs, 1));
        }
        if (const int statsDelayMs = m_StatsOverlay ? m_StatsOverlay->nextEventDelayMs() : -1;
            statsDelayMs >= 0) {
            waitTimeoutMs = qMin(waitTimeoutMs, qMax(statsDelayMs, 1));
        }
        if (const int menuEdgeDelayMs = overlayMenuEdgeTriggerDelayMs(); menuEdgeDelayMs >= 0) {
            waitTimeoutMs = qMin(waitTimeoutMs, qMax(menuEdgeDelayMs, 1));
        }
        if (m_ResolutionMatch.deadline != 0) {
            // Wake up when the window resize debounce settles
            const int matchDelayMs = (int)(Sint32)(m_ResolutionMatch.deadline - SDL_GetTicks());
            waitTimeoutMs = qMin(waitTimeoutMs, qMax(matchDelayMs, 1));
        }
        if (m_ResolutionMatch.decoderResetPending) {
            waitTimeoutMs = qMin(waitTimeoutMs, 10);
        }
        if (m_LiveResolutionTransaction.isActive()) {
            const int transactionDelayMs =
                (int)(Sint32)(m_LiveResolutionTransaction.deadline() - SDL_GetTicks());
            waitTimeoutMs = qMin(waitTimeoutMs, qMax(transactionDelayMs, 1));
        }
#ifdef MOONLIGHT_ENABLE_FUNCTION_TESTS
        if (const int replayDelayMs = m_StylusReplayTest ? m_StylusReplayTest->nextDelayMs() : -1;
            replayDelayMs >= 0) {
            waitTimeoutMs = qMin(waitTimeoutMs, replayDelayMs);
        }
#endif
        if (!SDL_WaitEventTimeout(&event, waitTimeoutMs)) {
            presence.runCallbacks();
            processClipboardHelperMessages();
            processFileMappingUxProbeResult();
            processFileMappingMountResult();
            processQtEventsDuringStream(true);
            processSunshineAbrFeedback();
            continue;
        }
#else
        // We explicitly use SDL_PollEvent() and SDL_Delay() because
        // SDL_WaitEvent() has an internal SDL_Delay(10) inside which
        // blocks this thread too long for high polling rate mice and high
        // refresh rate displays.
        if (!SDL_PollEvent(&event)) {
#ifndef STEAM_LINK
            SDL_Delay(1);
#else
            // Waking every 1 ms to process input is too much for the low performance
            // ARM core in the Steam Link, so we will wait 10 ms instead.
            SDL_Delay(10);
#endif
            presence.runCallbacks();
            processClipboardHelperMessages();
            processFileMappingUxProbeResult();
            processFileMappingMountResult();
            processQtEventsDuringStream();
            processSunshineAbrFeedback();
            continue;
        }
#endif
#ifdef MOONLIGHT_ENABLE_FUNCTION_TESTS
        // Developer-only replay isolation state, evaluated once per SDL event.
        const bool filterLocalMouseForStylusReplay =
            m_StylusReplayTest && m_StylusReplayTest->shouldFilterLocalMouseInput();
#endif
        const bool recoveryNotification =
            event.type == SDL_USEREVENT && event.user.code == SDL_CODE_CONNECTION_INTERRUPTED;
        if (recoveryNotification) {
            event.type = SDL_QUIT;
        } else if (m_RecoveryBudget.active() && !m_ConnectionCancel && !m_ShouldExit &&
                   (event.type == SDL_QUIT ||
                    (event.type == SDL_KEYDOWN && event.key.keysym.sym == SDLK_ESCAPE) ||
                    (event.type == SDL_WINDOWEVENT &&
                     event.window.event == SDL_WINDOWEVENT_CLOSE))) {
            setShouldExit();
            event.type = SDL_QUIT;
        }
        switch (event.type) {
        case SDL_QUIT:
            // If the connection was interrupted by a transient network problem
            // (rather than a user-initiated quit), try to silently reconnect
            // before tearing the session down.
            if (m_ConnectionInterrupted && !m_ShouldExit) {
#ifdef MOONLIGHT_ENABLE_FUNCTION_TESTS
                // A replay timeline belongs to one protocol connection. Do not
                // resume overdue samples against a newly established session.
                if (m_StylusReplayTest) {
                    m_StylusReplayTest->stop(false);
                }
#endif
                m_ConnectionInterrupted = false;
                if (tryReconnect()) {
                    // Streaming resumed; keep running the event loop
                    continue;
                }

                // Reconnect gave up or was cancelled. Show the original
                // termination error (unless the user asked to quit) and
                // fall through to cleanup.
                if (!m_ShouldExit) {
                    displayTerminationError(m_LastTerminationErrorCode);
                }
            }
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Quit event received");
            goto DispatchDeferredCleanup;

        case SDL_USEREVENT:
            if (event.user.code == SDL_CODE_APPLY_STREAM_QUALITY) {
                if (!applyPendingStreamQualityChange()) {
                    goto DispatchDeferredCleanup;
                }
                break;
            }
            if (event.user.code == SDL_CODE_APPLY_STREAM_CONFIGURATION) {
                if (!applyPendingStreamConfigurationChange()) {
                    goto DispatchDeferredCleanup;
                }
                break;
            }
            handleSdlUserEvent(event.user);
            break;

        case SDL_DROPBEGIN:
        case SDL_DROPFILE:
        case SDL_DROPTEXT:
        case SDL_DROPCOMPLETE:
            handleFileDropEvent(event);
            break;

        case SDL_WINDOWEVENT:
            // Early handling of some events
            switch (event.window.event) {
            case SDL_WINDOWEVENT_FOCUS_LOST:
                m_WaylandOverlayShortcutPressed = false;
                m_StreamInputFocused = false;
                updateAudioMuteState();
                m_InputHandler->notifyFocusLost();
                // Close overlay menu when main window loses focus
                if (m_MenuPanel && m_MenuPanel->isMenuVisible()) {
                    m_MenuPanel->closeMenu();
                }
                syncQtOverlayWindowsWithSdlWindowState();
                break;
            case SDL_WINDOWEVENT_FOCUS_GAINED:
                m_InputHandler->reloadShortcuts();
                m_StreamInputFocused = true;
                updateAudioMuteState();
                m_InputHandler->notifyFocusGained();
                syncQtOverlayWindowsWithSdlWindowState();
                break;
            case SDL_WINDOWEVENT_LEAVE:
                m_InputHandler->notifyMouseLeave();
                break;
            case SDL_WINDOWEVENT_HIDDEN:
            case SDL_WINDOWEVENT_MINIMIZED:
            case SDL_WINDOWEVENT_RESTORED:
            case SDL_WINDOWEVENT_SHOWN:
            case SDL_WINDOWEVENT_MOVED:
            case SDL_WINDOWEVENT_SIZE_CHANGED:
            case SDL_WINDOWEVENT_MAXIMIZED:
#if SDL_VERSION_ATLEAST(2, 0, 18)
            case SDL_WINDOWEVENT_DISPLAY_CHANGED:
#endif
                // Cocoa 在全屏切换结束之后才发这个事件，拿它当「窗口已落定」的信号
                hideGuiWindowWhenSettled(true);
                syncQtOverlayWindowsWithSdlWindowState();
                updateWindowModeMenuState();
                // 远端光标的尺寸是按窗口的 backing 比例算的（见 getRemoteCursorScale()），
                // 换屏、改分辨率、改缩放都会让它失效。挂在这一组事件上而不是只挂
                // DISPLAY_CHANGED：同一块屏上改系统缩放只会发 SIZE_CHANGED。
                // 比例没变时这个调用会直接返回，挂宽一点不亏。
                m_InputHandler->refreshRemoteCursorScale();
                m_InputHandler->updateKeyboardGrabState();

                // Restoring alone doesn't resize the window, so only retry a match
                // that was skipped. Re-requesting otherwise would revert
                // resolution changes the host made on its own.
                if (event.window.event == SDL_WINDOWEVENT_SIZE_CHANGED ||
                    (event.window.event == SDL_WINDOWEVENT_RESTORED &&
                     m_ResolutionMatch.deferred)) {
                    scheduleWindowResolutionMatch();
                }
                break;
            }

            presence.runCallbacks();

            // Advisory window-state notifications for the Nonary VRR pacer, ported
            // from Nonary/moonlight-qt@c822745 (GPLv3): it discards queued work
            // while minimized/hidden. Other pacers never see these flags.
            if (m_VideoDecoder != nullptr && m_Preferences->enableVrr &&
                m_Preferences->vrrImplementation == StreamingPreferences::VRR_IMPL_NONARY) {
                uint32_t advisoryFlags = 0;
                switch (event.window.event) {
                case SDL_WINDOWEVENT_MINIMIZED:
                case SDL_WINDOWEVENT_HIDDEN:
                    advisoryFlags = WINDOW_STATE_CHANGE_MINIMIZED;
                    break;
                case SDL_WINDOWEVENT_RESTORED:
                case SDL_WINDOWEVENT_SHOWN:
                    advisoryFlags = WINDOW_STATE_CHANGE_RESTORED;
                    break;
                }
                if (advisoryFlags != 0) {
                    WINDOW_STATE_CHANGE_INFO advisoryInfo = {};
                    advisoryInfo.window = m_Window;
                    advisoryInfo.stateChangeFlags = advisoryFlags;
                    m_VideoDecoder->notifyWindowChanged(&advisoryInfo);
                }
            }

            // Capture the mouse on SDL_WINDOWEVENT_ENTER if needed
            if (needsFirstEnterCapture && event.window.event == SDL_WINDOWEVENT_ENTER) {
                m_InputHandler->setCaptureActive(true);
                needsFirstEnterCapture = false;
            }

            // We want to recreate the decoder for resizes (full-screen toggles) and the initial shown event.
            // We use SDL_WINDOWEVENT_SIZE_CHANGED rather than SDL_WINDOWEVENT_RESIZED because the latter doesn't
            // seem to fire when switching from windowed to full-screen on X11.
            if (event.window.event != SDL_WINDOWEVENT_SIZE_CHANGED &&
                (event.window.event != SDL_WINDOWEVENT_SHOWN || m_VideoDecoder != nullptr)) {
                // Check that the window display hasn't changed. If it has, we want
                // to recreate the decoder to allow it to adapt to the new display.
                // This will allow Pacer to pull the new display refresh rate.
#if SDL_VERSION_ATLEAST(2, 0, 18)
                // On SDL 2.0.18+, there's an event for this specific situation
                if (event.window.event != SDL_WINDOWEVENT_DISPLAY_CHANGED) {
                    break;
                }
#else
                // Prior to SDL 2.0.18, we must check the display index for each window event
                if (SDL_GetWindowDisplayIndex(m_Window) == currentDisplayIndex) {
                    break;
                }
#endif
            }
#ifdef Q_OS_WIN32
            // We can get a resize event after being minimized. Recreating the renderer at that time can cause
            // us to start drawing on the screen even while our window is minimized. Minimizing on Windows also
            // moves the window to -32000, -32000 which can cause a false window display index change. Avoid
            // that whole mess by never recreating the decoder if we're minimized.
            else if (SDL_GetWindowFlags(m_Window) & SDL_WINDOW_MINIMIZED) {
                break;
            }
#endif

            if (m_FlushingWindowEventsRef > 0) {
                // Ignore window events for renderer reset if flushing
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Dropping window event during flush: %d (%d %d)",
                            event.window.event,
                            event.window.data1,
                            event.window.data2);
                break;
            }

            // Allow the renderer to handle the state change without being recreated
            if (m_VideoDecoder) {
                bool forceRecreation = false;

                WINDOW_STATE_CHANGE_INFO windowChangeInfo = {};
                windowChangeInfo.window = m_Window;

                if (event.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) {
                    windowChangeInfo.stateChangeFlags |= WINDOW_STATE_CHANGE_SIZE;

                    windowChangeInfo.width = event.window.data1;
                    windowChangeInfo.height = event.window.data2;
                }

                int newDisplayIndex = currentDisplayIndex;
                if (m_WaylandStreamWindow == nullptr) {
                    newDisplayIndex = SDL_GetWindowDisplayIndex(m_Window);
                }
                if (m_WaylandStreamWindow == nullptr && newDisplayIndex != currentDisplayIndex) {
                    windowChangeInfo.stateChangeFlags |= WINDOW_STATE_CHANGE_DISPLAY;

                    windowChangeInfo.displayIndex = newDisplayIndex;

                    // If the refresh rates have changed, we will need to go through the full
                    // decoder recreation path to ensure Pacer is switched to the new display
                    // and that we apply any V-Sync disablement rules that may be needed for
                    // this display.
                    SDL_DisplayMode oldMode, newMode;
                    if (SDL_GetCurrentDisplayMode(currentDisplayIndex, &oldMode) < 0 ||
                            SDL_GetCurrentDisplayMode(newDisplayIndex, &newMode) < 0 ||
                            oldMode.refresh_rate != newMode.refresh_rate) {
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                    "Forcing renderer recreation due to refresh rate change between displays");
                        forceRecreation = true;
                    }
                }

                if (!forceRecreation && m_VideoDecoder->notifyWindowChanged(&windowChangeInfo)) {
                    // Update the window display mode based on our current monitor
                    // NB: Avoid a useless modeset by only doing this if it changed.
                    if (newDisplayIndex != currentDisplayIndex) {
                        currentDisplayIndex = newDisplayIndex;
                        updateOptimalWindowDisplayMode();
                    }

                    break;
                }
            }

            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Recreating renderer for window event: %d (%d %d)",
                        event.window.event,
                        event.window.data1,
                        event.window.data2);

            // Fall through
        case SDL_RENDER_DEVICE_RESET: {
            HangWatchdog::Stage hangStage("reset");

            if (event.type != SDL_WINDOWEVENT) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "Recreating renderer by internal request: %d",
                            event.type);
            }

            SDL_LockMutex(m_DecoderLock);

            // Destroy the old decoder
            delete m_VideoDecoder;

            // Insert a barrier to discard any additional window events
            // that could cause the renderer to be and recreated again.
            // We don't use SDL_FlushEvent() here because it could cause
            // important events to be lost.
            flushWindowEvents();

            // Update the window display mode based on our current monitor
            // NB: Avoid a useless modeset by only doing this if it changed.
            if (m_WaylandStreamWindow == nullptr &&
                currentDisplayIndex != SDL_GetWindowDisplayIndex(m_Window)) {
                currentDisplayIndex = SDL_GetWindowDisplayIndex(m_Window);
                updateOptimalWindowDisplayMode();
            }

            // Now that the old decoder is dead, flush any events it may
            // have queued to reset itself (if this reset was the result
            // of device loss or an internal error).
            SDL_PumpEvents();
            SDL_FlushEvent(SDL_RENDER_DEVICE_RESET);

            {
                // If the stream exceeds the display refresh rate (plus some slack),
                // forcefully disable V-sync to allow the stream to render faster
                // than the display.
                // VRR mode turns off V-Sync and frame pacing and presents
                // each frame on arrival instead.
                int displayHz = StreamUtils::getDisplayRefreshRate(m_Window);
                const bool tryNonaryVrr =
                    m_Preferences->vrrImplementation == StreamingPreferences::VRR_IMPL_NONARY;
                const VrrPolicy::SyncDecision sync = VrrPolicy::decide(
                    { m_Preferences->enableVsync, m_Preferences->framePacing,
                      m_Preferences->enableVrr, m_StreamConfig.fps, displayHz, tryNonaryVrr });
                const bool smoothVrr = VrrPolicy::smoothEnabled(
                    sync.enableVrr, m_Preferences->vrrSmooth, tryNonaryVrr);
                if (m_Preferences->enableVsync && !sync.enableVsync && !sync.enableVrr) {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "Disabling V-sync because refresh rate limit exceeded");
                }
                // The Nonary pacer has no present cap (0); it drops only above refresh
                m_VrrPresentCapFps = !sync.enableVrr ? -1 : sync.nonaryVrr ? 0 : sync.presentCapFps;
                if (sync.enableVrr && sync.nonaryVrr) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "VRR mode (Nonary pacer, latency mode %d): %d FPS stream on a "
                                "%d Hz display",
                                static_cast<int>(m_Preferences->vrrLatencyMode), m_StreamConfig.fps,
                                displayHz);
                } else if (sync.enableVrr) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "VRR mode: %d FPS stream on a %d Hz display, presents at least one "
                                "refresh apart, dropping a frame only when a newer one is ready",
                                m_StreamConfig.fps, displayHz);
                    if (sync.streamAboveVrrRange && !m_VrrRangeWarningShown) {
                        m_VrrRangeWarningShown = true;
                        SDL_LogWarn(
                            SDL_LOG_CATEGORY_APPLICATION,
                            "VRR mode: stream FPS is above the VRR range; frames will be dropped");
                        showStreamingToast(tr("VRR: this %1 FPS stream is faster than the %2 Hz "
                                              "display can follow, so some frames are dropped. "
                                              "Stream at %3 FPS or lower for the smoothest VRR.")
                                               .arg(m_StreamConfig.fps)
                                               .arg(displayHz)
                                               .arg(displayHz),
                                           8000);
                    }
                }

                // Choose a new decoder (hopefully the same one, but possibly
                // not if a GPU was removed or something).
                if (!chooseDecoder(
                        m_Preferences->videoDecoderSelection, m_Preferences->rendererSelection,
                        m_Window, m_ActiveVideoFormat, m_ActiveVideoWidth, m_ActiveVideoHeight,
                        m_ActiveVideoFrameRate, sync.enableVsync, sync.enableVrr,
                        sync.enableFramePacing, m_Preferences->videoEnhancement,
                        m_Preferences->ignoreAspectRatio, false, s_ActiveSession->m_VideoDecoder,
                        sync.nonaryVrr ? StreamingPreferences::VRR_IMPL_NONARY
                                       : StreamingPreferences::VRR_IMPL_FORK,
                        m_Preferences->vrrLatencyMode, displayHz, smoothVrr)) {
                    SDL_UnlockMutex(m_DecoderLock);
                    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                                 "Failed to recreate decoder after reset");
                    emit displayLaunchError(tr("Unable to initialize video decoder. Please check your streaming settings and try again."));
                    goto DispatchDeferredCleanup;
                }

                if (sync.nonaryVrr && !m_VideoDecoder->isNonaryVrrActive()) {
                    // Recreate the decoder with the fork's VRR policy (V-Sync off,
                    // tearing allowed) before anything can render with it
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "Nonary VRR pacer unavailable for this renderer/window; "
                                "recreating the decoder with the fork VRR limiter");
                    delete s_ActiveSession->m_VideoDecoder;
                    s_ActiveSession->m_VideoDecoder = nullptr;
                    const VrrPolicy::SyncDecision forkSync = VrrPolicy::decide(
                        { m_Preferences->enableVsync, m_Preferences->framePacing,
                          m_Preferences->enableVrr, m_StreamConfig.fps, displayHz, false });
                    m_VrrPresentCapFps = forkSync.presentCapFps;
                    if (!chooseDecoder(
                            m_Preferences->videoDecoderSelection, m_Preferences->rendererSelection,
                            m_Window, m_ActiveVideoFormat, m_ActiveVideoWidth, m_ActiveVideoHeight,
                            m_ActiveVideoFrameRate, forkSync.enableVsync, forkSync.enableVrr,
                            forkSync.enableFramePacing, m_Preferences->videoEnhancement,
                            m_Preferences->ignoreAspectRatio, false,
                            s_ActiveSession->m_VideoDecoder, StreamingPreferences::VRR_IMPL_FORK,
                            m_Preferences->vrrLatencyMode, displayHz, false)) {
                        SDL_UnlockMutex(m_DecoderLock);
                        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                                     "Failed to recreate decoder after reset");
                        emit displayLaunchError(tr("Unable to initialize video decoder. Please "
                                                   "check your streaming settings and try again."));
                        goto DispatchDeferredCleanup;
                    }
                }

                // SDL_CreateRenderer() may recreate the platform window while
                // retaining the SDL_Window object. Refresh native input hooks
                // after renderer creation so they follow the replacement window.
                m_InputHandler->setWindow(m_Window);
#ifdef Q_OS_DARWIN
                if (m_MacQtEventPumpInputGuard) {
                    m_MacQtEventPumpInputGuard->setStreamingWindow(m_Window);
                }
#endif

                // As of SDL 2.0.12, SDL_RecreateWindow() doesn't carry over mouse capture
                // or mouse hiding state to the new window. By capturing after the decoder
                // is set up, this ensures the window re-creation is already done.
                if (needsPostDecoderCreationCapture) {
                    m_InputHandler->setCaptureActive(true);
                    needsPostDecoderCreationCapture = false;
                }
            }

            if (m_LiveResolutionTransaction.decoderResetCompleted(m_ConnectionGeneration.load())) {
                m_LiveResolutionAwaitingFirstFrame = true;
            }

            // Request an IDR frame to complete the reset
            LiRequestIdrFrame();

            // Set HDR mode. We may miss the callback if we're in the middle
            // of recreating our decoder at the time the HDR transition happens.
            m_VideoDecoder->setHdrMode(LiGetCurrentHostDisplayHdrMode());

            // The stream resolution may have changed (host resolution change or reconnect)
            m_InputHandler->setStreamDimensions(m_ActiveVideoWidth, m_ActiveVideoHeight);

            // After a window resize, we need to reset the pointer lock region
            m_InputHandler->updatePointerRegionLock();

            SDL_UnlockMutex(m_DecoderLock);
            break;
        }
        case SDL_KEYUP:
        case SDL_KEYDOWN: {
            presence.runCallbacks();
            if (handleOverlayMenuShortcutEvent(event.key)) {
                break;
            }
            // Escape follows the same back/close rule as the controller. Swallow
            // both halves of the key press so it cannot reach the remote app.
            if (m_MenuPanel && (m_MenuPanel->isMenuVisible() || m_MenuPanel->isClosing()) &&
                event.key.keysym.sym == SDLK_ESCAPE) {
                if (event.type == SDL_KEYUP && m_MenuPanel->isMenuVisible()) {
                    m_MenuPanel->gamepadBack();
                }
                break;
            }
            // While the menu is open, its navigation keys drive it and never
            // reach the host (both halves are swallowed, like Escape).
            if (m_MenuPanel && (m_MenuPanel->isMenuVisible() || m_MenuPanel->isClosing())) {
                const int menuKey = overlayMenuNavigationKey(event.key);
                if (menuKey != 0) {
                    if (event.type == SDL_KEYDOWN && m_MenuPanel->isMenuVisible()) {
                        m_MenuPanel->handleNavigationKey(menuKey);
                    }
                    break;
                }
            }
            // Escape also ends moving the performance overlay
            if (m_StatsOverlay && m_StatsOverlay->isEditing() &&
                event.key.keysym.sym == SDLK_ESCAPE) {
                if (event.type == SDL_KEYUP) {
                    m_StatsOverlay->endEditing();
                }
                break;
            }
            // The overlay menu shortcut is matched (and its key-up swallowed)
            // by the input handler's shortcut matcher.
            m_InputHandler->handleKeyEvent(&event.key);
            break;
        }
        case SDL_MOUSEBUTTONDOWN:
        case SDL_MOUSEBUTTONUP:
        {
            presence.runCallbacks();

#ifdef MOONLIGHT_ENABLE_FUNCTION_TESTS
            // Developer-only replay isolation. The .dat format contains only
            // pen samples; this option suppresses concurrent local SDL mouse
            // input so it cannot alter the remote result under test.
            if (filterLocalMouseForStylusReplay) {
                break;
            }
#endif

            // Dismiss on release so the entire outside click stays local;
            // neither a press nor an unmatched release reaches the host.
            if (m_MenuPanel && (m_MenuPanel->isMenuVisible() || m_MenuPanel->isClosing())) {
                if (event.type == SDL_MOUSEBUTTONUP) {
                    const QPoint pointerPosition =
                        m_MenuDetached || m_WaylandStreamWindow == nullptr
                            ? QCursor::pos()
                            : qtOverlayPositionForSdlPoint(event.button.x, event.button.y);
                    m_MenuPanel->dismissOnOutsideClick(pointerPosition);
                }
                break;
            }

            // A click on the stream outside the overlay ends moving it
            if (m_StatsOverlay && m_StatsOverlay->isEditing()) {
                if (event.type == SDL_MOUSEBUTTONUP) {
                    m_StatsOverlay->endEditing();
                }
                break;
            }

            // Gamescope can route pointer input for an override-redirect Qt
            // button to the SDL stream window. Forward button events so the
            // fixed overlay control remains usable even when Qt receives no
            // mouse events for its X11 surface.
            if (m_MenuButton && event.button.button == SDL_BUTTON_LEFT &&
                m_WaylandStreamWindow == nullptr && m_OverlayMenuOptions.buttonEnabled) {
                const QPoint pointerPosition =
                    qtOverlayPositionForSdlPoint(event.button.x, event.button.y);
                const bool handled =
                    event.type == SDL_MOUSEBUTTONDOWN
                        ? m_MenuButton->handleExternalMousePress(pointerPosition)
                        : m_MenuButton->handleExternalMouseRelease(pointerPosition);
                if (handled) {
                    break;
                }
            }

            m_InputHandler->handleMouseButtonEvent(&event.button);
            break;
        }
        case SDL_MOUSEMOTION:
        {
#ifdef MOONLIGHT_ENABLE_FUNCTION_TESTS
            if (filterLocalMouseForStylusReplay) {
                break;
            }
#endif
            const bool qtWaylandOverlay = m_WaylandStreamWindow != nullptr;
            const QPoint overlayPointerPosition =
                qtWaylandOverlay ? qtOverlayPositionForSdlPoint(event.motion.x, event.motion.y)
                                 : QPoint();

            if (m_MenuButton && !qtWaylandOverlay && m_OverlayMenuOptions.buttonEnabled &&
                m_MenuButton->handleExternalMouseMove(
                    qtOverlayPositionForSdlPoint(event.motion.x, event.motion.y),
                    (event.motion.state & SDL_BUTTON_LMASK) != 0)) {
                break;
            }

            if (m_MenuPanel && m_MenuPanel->isMenuVisible()) {
                break;
            }

            // Qt overlay menu: edge detection with debounce (500ms cooldown after close)
            // Disabled and button modes do not perform per-motion edge checks.
            // Relative motion carries captured game input rather than a stable
            // pointer location, so it must never be interpreted as an edge hit.
            if (m_MenuPanel && (!qtWaylandOverlay || !SDL_GetRelativeMouseMode()) &&
                !m_MenuPanel->isMenuVisible() && !m_MenuPanel->isClosing() &&
                m_OverlayMenuOptions.legacyEdgeTrigger) {
                Uint32 elapsed = SDL_GetTicks() - m_MenuCloseTicks;
                if (elapsed > 500) {
                    bool atEdge = false;
                    if (qtWaylandOverlay) {
                        const QRect parentRect = qtOverlayParentGeometry();
                        switch (m_Preferences->overlayMenuPosition) {
                        case StreamingPreferences::OMP_LEFT_EDGE:
                            atEdge = overlayPointerPosition.x() <= parentRect.left() + 5;
                            break;
                        case StreamingPreferences::OMP_TOP_EDGE:
                            atEdge = overlayPointerPosition.y() <= parentRect.top() + 5;
                            break;
                        case StreamingPreferences::OMP_DISABLED:
                        case StreamingPreferences::OMP_BUTTON:
                            break;
                        case StreamingPreferences::OMP_RIGHT_EDGE:
                        default:
                            atEdge = overlayPointerPosition.x() >= parentRect.right() - 5;
                            break;
                        }
                    } else {
                        int windowWidth = 0;
                        SDL_GetWindowSize(m_Window, &windowWidth, nullptr);
                        switch (m_Preferences->overlayMenuPosition) {
                        case StreamingPreferences::OMP_LEFT_EDGE:
                            atEdge = event.motion.x <= 5;
                            break;
                        case StreamingPreferences::OMP_TOP_EDGE:
                            atEdge = event.motion.y <= 5;
                            break;
                        case StreamingPreferences::OMP_DISABLED:
                        case StreamingPreferences::OMP_BUTTON:
                            break;
                        case StreamingPreferences::OMP_RIGHT_EDGE:
                        default:
                            atEdge = event.motion.x >= windowWidth - 5;
                            break;
                        }
                    }
                    if (atEdge) {
                        showQtOverlayMenu(qtWaylandOverlay ? overlayPointerPosition
                                                           : QCursor::pos());
                        break;
                    }
                }
            }

            m_InputHandler->handleMouseMotionEvent(&event.motion);
            break;
        }
        case SDL_MOUSEWHEEL:
#ifdef MOONLIGHT_ENABLE_FUNCTION_TESTS
            if (filterLocalMouseForStylusReplay) {
                break;
            }
#endif
            m_InputHandler->handleMouseWheelEvent(&event.wheel);
            break;
        case SDL_CONTROLLERAXISMOTION:
            // When menu is visible, consume axis events to prevent game input
            if (m_MenuPanel && m_MenuPanel->isMenuVisible()) {
                break;
            }
            m_InputHandler->handleControllerAxisEvent(&event.caxis);
            break;
        case SDL_CONTROLLERBUTTONDOWN:
        case SDL_CONTROLLERBUTTONUP:
            presence.runCallbacks();
            // When Qt overlay menu is visible, handle gamepad navigation
            if (m_MenuPanel && m_MenuPanel->isMenuVisible()) {
                if (event.cbutton.state == SDL_PRESSED) {
                    switch (event.cbutton.button) {
                    case SDL_CONTROLLER_BUTTON_DPAD_UP:
                        m_MenuPanel->gamepadMoveUp();
                        break;
                    case SDL_CONTROLLER_BUTTON_DPAD_DOWN:
                        m_MenuPanel->gamepadMoveDown();
                        break;
                    case SDL_CONTROLLER_BUTTON_DPAD_LEFT:
                        m_MenuPanel->gamepadMoveHorizontal(-1);
                        break;
                    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT:
                        m_MenuPanel->gamepadMoveHorizontal(1);
                        break;
                    case SDL_CONTROLLER_BUTTON_LEFTSHOULDER:
                        m_MenuPanel->gamepadSwitchTab(-1);
                        break;
                    case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER:
                        m_MenuPanel->gamepadSwitchTab(1);
                        break;
                    case SDL_CONTROLLER_BUTTON_A:
                        m_MenuPanel->gamepadSelect();
                        break;
                    case SDL_CONTROLLER_BUTTON_B:
                    case SDL_CONTROLLER_BUTTON_START:
                        m_MenuPanel->gamepadBack();
                        break;
                    default:
                        break;
                    }
                }
                break;
            }
            m_InputHandler->handleControllerButtonEvent(&event.cbutton);
            break;
#if SDL_VERSION_ATLEAST(2, 0, 14)
        case SDL_CONTROLLERSENSORUPDATE:
            m_InputHandler->handleControllerSensorEvent(&event.csensor);
            break;
        case SDL_CONTROLLERTOUCHPADDOWN:
        case SDL_CONTROLLERTOUCHPADUP:
        case SDL_CONTROLLERTOUCHPADMOTION:
            m_InputHandler->handleControllerTouchpadEvent(&event.ctouchpad);
            break;
#endif
#if SDL_VERSION_ATLEAST(2, 24, 0)
        case SDL_JOYBATTERYUPDATED:
            m_InputHandler->handleJoystickBatteryEvent(&event.jbattery);
            break;
#endif
        case SDL_CONTROLLERDEVICEADDED:
        case SDL_CONTROLLERDEVICEREMOVED:
            m_InputHandler->handleControllerDeviceEvent(&event.cdevice);
            updateDualSenseHapticsControllerTarget();
            break;
        case SDL_JOYDEVICEADDED:
            m_InputHandler->handleJoystickArrivalEvent(&event.jdevice);
            break;
        case SDL_FINGERDOWN:
        case SDL_FINGERMOTION:
        case SDL_FINGERUP:
            if (m_MenuButton && m_WaylandStreamWindow == nullptr &&
                m_OverlayMenuOptions.buttonEnabled) {
                const QRect parentRect = qtOverlayParentGeometry();
                const QPoint pointerPosition(
                    parentRect.x() + qRound(event.tfinger.x * parentRect.width()),
                    parentRect.y() + qRound(event.tfinger.y * parentRect.height()));
                bool handled = false;
                if (event.type == SDL_FINGERDOWN) {
                    handled = m_MenuButton->handleExternalTouchPress(event.tfinger.fingerId,
                                                                     pointerPosition);
                } else if (event.type == SDL_FINGERMOTION) {
                    handled = m_MenuButton->handleExternalTouchMove(event.tfinger.fingerId,
                                                                    pointerPosition);
                } else {
                    handled = m_MenuButton->handleExternalTouchRelease(event.tfinger.fingerId,
                                                                       pointerPosition);
                }
                if (handled) {
                    break;
                }
            }
            m_InputHandler->handleTouchFingerEvent(&event.tfinger);
            break;
        case SDL_DISPLAYEVENT:
            switch (event.display.event) {
            case SDL_DISPLAYEVENT_CONNECTED:
            case SDL_DISPLAYEVENT_DISCONNECTED:
                m_InputHandler->updatePointerRegionLock();
                break;
            }
            break;
        }

        processClipboardHelperMessages();
        processFileMappingUxProbeResult();
        processFileMappingMountResult();
        processQtEventsDuringStream();
#ifdef MOONLIGHT_ENABLE_FUNCTION_TESTS
        if (m_StylusReplayTest) {
            m_StylusReplayTest->process();
        }
#endif

        // Deferred microphone toggle — runs outside processEvents() to avoid
        // heap corruption when creating QAudioSource within nested event loops
        if (m_PendingMicToggle) {
            m_PendingMicToggle = false;
            if (m_MicStream) {
                stopMicrophone();
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "Microphone stopped via overlay menu");
            } else {
                startMicrophone();
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Microphone %s via overlay menu",
                            m_MicStream ? "started" : "failed to start");
            }
            // Update the toggle state in menu
            if (m_MenuPanel) {
                m_MenuPanel->updateMicrophoneState(m_MicStream != nullptr);
            }
        }
    }

DispatchDeferredCleanup:
    // Switch back to synchronous logging mode
    StreamUtils::exitAsyncLoggingMode();

    if (m_ClipboardHelper != nullptr) {
        m_ClipboardHelper->processPendingMessages();
        stopClipboardHelper();
    }

#ifdef MOONLIGHT_ENABLE_FUNCTION_TESTS
    m_WasCapturedBeforeStylusReplayPanel = false;
    m_StylusReplayTest.reset();
#endif

    cleanupFileMappingMount();

    // Destroy the Qt overlay menu panel
    if (m_MenuPanel) {
        m_MenuPanel->closeMenu();
        delete m_MenuPanel;
        m_MenuPanel = nullptr;
    }

    // Destroy the Qt overlay menu button
    if (m_MenuButton) {
        m_MenuButton->hideButton();
#if defined(Q_OS_WIN32) || defined(Q_OS_DARWIN) || \
        defined(HAVE_LINUX_DISPLAY_EVENT_MONITOR)
        m_MenuButton->setEventWakeCallback({});
#endif
        delete m_MenuButton;
        m_MenuButton = nullptr;
    }

    m_StatsOverlay.reset();

    // Destroy the Qt overlay toast
    if (m_Toast) {
        m_Toast->dismissImmediately();
        delete m_Toast;
        m_Toast = nullptr;
    }
#ifdef Q_OS_DARWIN
    m_MacQtEventPumpInputGuard.reset();
#endif

    // Uncapture the mouse and hide the window immediately,
    // so we can return to the Qt GUI ASAP.
    m_InputHandler->setCaptureActive(false);
    SDL_EnableScreenSaver();
    SDL_SetHint(SDL_HINT_TIMER_RESOLUTION, "0");
    if (QGuiApplication::platformName() == "eglfs") {
        QGuiApplication::restoreOverrideCursor();
    }

    // Raise any keys that are still down
    m_InputHandler->raiseAllKeys(true, true, true);

    // Destroy the input handler now. This must be destroyed
    // before allowwing the UI to continue execution or it could
    // interfere with SDLGamepadKeyNavigation.
    if (m_DualSenseHapticsRenderer != nullptr) {
        m_DualSenseHapticsRenderer->setControllerTarget(-1);
    }
    stopControllerRumbleAtConnectionBoundary(m_InputHandler);
    delete m_InputHandler;
    m_InputHandler = nullptr;

    // Destroy the decoder, since this must be done on the main thread
    // NB: This must happen before LiStopConnection() for pull-based
    // decoders.
    stopSunshineAbr();
    SDL_LockMutex(m_DecoderLock);
    delete m_VideoDecoder;
    m_VideoDecoder = nullptr;
    SDL_UnlockMutex(m_DecoderLock);

    // No more stats windows are coming
    finishSessionStatsRecorder();

    // Propagate state changes from the SDL window back to the Qt window
    //
    // NB: We're making a conscious decision not to propagate the maximized
    // or normal state of the window here. The thinking is that users may
    // routinely maximize the streaming window simply to view the stream
    // in a larger window, but they don't necessarily want the UI in such
    // a large window.
    const bool endedWindowed = streamingWindowMode() == WindowMode::Windowed;
    const bool keepGuiMinimized = endedWindowed && isStreamingWindowMinimized();
    if (endedWindowed && m_QtWindow != nullptr && m_Window != nullptr) {
#if QT_VERSION >= QT_VERSION_CHECK(5, 10, 0)
        if (keepGuiMinimized) {
            m_QtWindow->setWindowStates(m_QtWindow->windowStates() | Qt::WindowMinimized);
        } else if (m_QtWindow->windowStates() & Qt::WindowMinimized) {
            m_QtWindow->setWindowStates(m_QtWindow->windowStates() & ~Qt::WindowMinimized);
        }
#else
        if (keepGuiMinimized) {
            m_QtWindow->setWindowState(Qt::WindowMinimized);
        } else if (m_QtWindow->windowState() & Qt::WindowMinimized) {
            m_QtWindow->setWindowState(Qt::WindowNoState);
        }
#endif
    }

    // This must be called after the decoder is deleted, because
    // the renderer may want to interact with the window
#ifdef HAS_QT_SDL_WAYLAND_BRIDGE
    WaylandQtSdlBridge::exposeGuiBeforeSdlTeardown(m_QtWindow, m_WaylandStreamWindow,
                                                   keepGuiMinimized);
    WaylandQtSdlBridge::forgetStreamWindow(m_Window);
#endif
    SDL_DestroyWindow(m_Window);
    m_Window = nullptr;

    // SDL only borrowed this wl_surface. Destroy the SDL wrapper first, then
    // release the Qt toplevel and its child overlay surfaces.
    delete m_WaylandStreamWindow;
    m_WaylandStreamWindow = nullptr;

    if (iconSurface != nullptr) {
        SDL_FreeSurface(iconSurface);
    }

    SDL_QuitSubSystem(SDL_INIT_VIDEO);
    // Release the forwarded USB device with the stream.
    teardownUsbTunnel();

    // Cleanup can take a while, so dispatch it to a worker thread.
    // When it is complete, it will release our s_ActiveSessionSemaphore
    // reference.
    QThreadPool::globalInstance()->start(new DeferredSessionCleanupTask(this));
}

#ifndef STEAM_LINK
void Session::startMicrophone()
{
    if (!m_MicStream) {
        m_MicStream = new MicStream(this);
        if (!m_MicStream->start()) {
            delete m_MicStream;
            m_MicStream = nullptr;
        }
    }
}

void Session::stopMicrophone()
{
    if (m_MicStream) {
        m_MicStream->stop();
        delete m_MicStream;
        m_MicStream = nullptr;
    }
}
#else
void Session::startMicrophone()
{
    // Microphone not supported on Steam Link
}

void Session::stopMicrophone()
{
    // Microphone not supported on Steam Link
}
#endif
