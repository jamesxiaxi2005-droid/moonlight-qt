#pragma once

#include "recoverybudget.h"

#include <QSemaphore>
#include <QPoint>
#include <QJsonArray>
#include <QQuickWindow>

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>

#include <Limelight.h>
#include <opus_multistream.h>
#include "settings/streamingpreferences.h"
#include "input/input.h"
#include "video/decoder.h"
#include "audio/renderers/renderer.h"
#include "video/overlaymanager.h"
#include "stats/streamstatsmodel.h"
#include "stats/sessionstatsrecorder.h"
#include "video/overlaymenupanel.h"
#include "video/overlaymenubutton.h"
#include "backend/usbforwardingtunnel.h"
#include "video/overlaytoast.h"
#include "backend/supercmds.h"
#include "streamquality.h"
#include "sunshineabrruntime.h"
#include "clipboardipc.h"
#include <QHash>

#include "transferqueue.h"
#include "transferthrottle.h"
#ifndef STEAM_LINK
#include "micstream.h"
#endif

class TransferWindow;

namespace FileMappingUx {
struct ProbeState;
struct MountState;
}

class DualSenseHapticsRenderer;
class HostCommandRunner;
class QScreen;
#ifdef Q_OS_DARWIN
class MacQtEventPumpInputGuard;
#endif
#ifdef MOONLIGHT_ENABLE_FUNCTION_TESTS
class StylusReplayTest;
#endif
class OverlayStatsController;

class SupportedVideoFormatList : public QList<int>
{
public:
    operator int() const
    {
        int value = 0;

        for (const int v : *this) {
            value |= v;
        }

        return value;
    }

    void
    removeByMask(int mask)
    {
        int i = 0;
        while (i < this->length()) {
            if (this->value(i) & mask) {
                this->removeAt(i);
            }
            else {
                i++;
            }
        }
    }

    void
    deprioritizeByMask(int mask)
    {
        QList<int> deprioritizedList;

        int i = 0;
        while (i < this->length()) {
            if (this->value(i) & mask) {
                deprioritizedList.append(this->takeAt(i));
            }
            else {
                i++;
            }
        }

        this->append(std::move(deprioritizedList));
    }

    int maskByServerCodecModes(int serverCodecModes)
    {
        int mask = 0;

        const QMap<int, int> mapping = {
            {SCM_H264, VIDEO_FORMAT_H264},
            {SCM_H264_HIGH8_444, VIDEO_FORMAT_H264_HIGH8_444},
            {SCM_HEVC, VIDEO_FORMAT_H265},
            {SCM_HEVC_MAIN10, VIDEO_FORMAT_H265_MAIN10},
            {SCM_HEVC_REXT8_444, VIDEO_FORMAT_H265_REXT8_444},
            {SCM_HEVC_REXT10_444, VIDEO_FORMAT_H265_REXT10_444},
            {SCM_AV1_MAIN8, VIDEO_FORMAT_AV1_MAIN8},
            {SCM_AV1_MAIN10, VIDEO_FORMAT_AV1_MAIN10},
            {SCM_AV1_HIGH8_444, VIDEO_FORMAT_AV1_HIGH8_444},
            {SCM_AV1_HIGH10_444, VIDEO_FORMAT_AV1_HIGH10_444},
        };

        for (QMap<int, int>::const_iterator it = mapping.cbegin(); it != mapping.cend(); ++it) {
            if (serverCodecModes & it.key()) {
                mask |= it.value();
                serverCodecModes &= ~it.key();
            }
        }

        // Make sure nobody forgets to update this for new SCM values
        SDL_assert(serverCodecModes == 0);

        int val = *this;
        return val & mask;
    }
};

class Session : public QObject
{
    Q_OBJECT

    friend class SdlInputHandler;
    friend class DeferredSessionCleanupTask;
    friend class AsyncConnectionStartThread;

public:
    explicit Session(NvComputer* computer,
                     NvApp& app,
                     StreamingPreferences *preferences = nullptr,
                     QString launchDisplayName = QString(),
                     std::optional<bool> launchUseVdd = std::nullopt);
    virtual ~Session();

    Q_INVOKABLE bool initialize(QQuickWindow* qtWindow);
    Q_INVOKABLE void start();
    Q_INVOKABLE void interrupt();
    Q_PROPERTY(QStringList launchWarnings MEMBER m_LaunchWarnings NOTIFY launchWarningsChanged);

    static
    void getDecoderInfo(SDL_Window* window,
                        bool& isHardwareAccelerated, bool& isFullScreenOnly,
                        bool& isHdrSupported, QSize& maxResolution);

    static Session* get()
    {
        return s_ActiveSession;
    }

    // Pull renderers bypass drSubmitDecodeUnit(). Only host frames, not
    // decoder self-test samples, should enable auto-reconnect.
    static void markVideoReceived();

    Overlay::OverlayManager& getOverlayManager()
    {
        return m_OverlayManager;
    }

    StreamStatsModel& getStatsModel() { return m_StatsModel; }

    // Summary of the stream that just ended, as SessionSummary::toVariantMap()
    // fields. Empty if it ended with an error or never produced stats.
    Q_INVOKABLE QVariantMap sessionSummary() const;

    // Where session stats CSVs are written
    static QString sessionStatsDirectory();

    void flushWindowEvents();

    void setShouldExit(bool quitHostApp = false);

    // These route window-state operations through Qt only for the native
    // Wayland stream window. All other platforms retain SDL's behavior.
    bool isStreamingWindowFullscreen() const;
    using WindowMode = OverlayMenuPanel::WindowMode;
    WindowMode streamingWindowMode() const;
    bool supportsStreamingWindowMode(WindowMode mode) const;
    bool setStreamingWindowMode(WindowMode mode);
    void updateWindowModeMenuState();
    bool handleWindowModeMenuAction(OverlayMenuPanel::MenuAction action);
    void restoreCaptureAfterWindowModeChange();
    bool isStreamingWindowBorderlessOnDisplay() const;
    bool usesQtWaylandStreamWindow() const;
    void minimizeStreamingWindow();

signals:
    void stageStarting(QString stage);

    void stageFailed(QString stage, int errorCode, QString failingPorts);

    void connectionStarted();

    void displayLaunchError(QString text);

    void quitStarting();

    void sessionFinished(int portTestResult);

    // Emitted after sessionFinished() when the session is ready to be destroyed
    void readyForDeletion();

    void launchWarningsChanged();

private:
    struct WaylandWindowSnapshot
    {
        QSize size;
        Qt::WindowStates states = Qt::WindowNoState;
        bool visible = false;
        QScreen* screen = nullptr;
        qreal devicePixelRatio = 0.0;
        qreal refreshRate = 0.0;
        bool valid = false;
    };

    void exec();

    bool startConnectionAsync();
    bool prepareConnectionAttemptControl();
    bool interruptConnectionAttemptIfStopped();
    void processRecoveryStatus();
    void logRestartRecoveryIneligibility();

    enum class ReconnectReason
    {
        ConnectionLost,      // unexpected network interruption
        StreamQualityChange, // user picked a new resolution/FPS mid-stream
    };

    // Attempt to silently re-establish a streaming session after an
    // unexpected network interruption, or restart it with a new
    // m_StreamConfig. Returns true if streaming resumed.
    bool tryReconnect(ReconnectReason reason = ReconnectReason::ConnectionLost,
                      bool* teardownStarted = nullptr);

    // In-stream "Stream Quality" menu (resolution/FPS for this session).
    void requestStreamQualityChange(const OverlayMenuPanel::StreamQualityRequest& request);
    // Runs on the stream loop. Returns false when the stream could not be
    // restarted and the session has to end.
    bool applyPendingStreamQualityChange();
    // Seam for switching resolution without reconnecting. Returns false when
    // the host can't, which is always the case today.
    bool tryApplyStreamQualityLive(const StreamQuality::Settings& target);
    void updateStreamQualityMenuState();
    struct PreparedStreamConfiguration;
    void
    requestStreamConfigurationChange(const OverlayMenuPanel::StreamConfigurationRequest& request);
    void reportStreamConfigurationNotApplied(const QString& reason);
    bool applyPendingStreamConfigurationChange();
    void updateStreamConfigurationMenuState();
    bool prepareStreamConfiguration(const OverlayMenuPanel::StreamConfigurationRequest& request,
                                    PreparedStreamConfiguration& prepared, QString& failureReason);
    void prioritizeVideoFormats(SupportedVideoFormatList& formats,
                                StreamingPreferences::VideoCodecConfig codec,
                                SDL_Window* testWindow, bool enableHdr, bool enableYuv444,
                                int width, int height, int frameRate, const QString& gfeVersion);
    void applyVideoFormatServerRestrictions(SupportedVideoFormatList& formats,
                                            int serverCodecModeSupport, int maxLumaPixelsHEVC,
                                            StreamingPreferences::VideoCodecConfig codec);
    void applyPreparedStreamConfiguration();

    struct PreparedStreamConfiguration
    {
        STREAM_CONFIGURATION streamConfig{};
        SupportedVideoFormatList videoFormats;
        DECODER_RENDERER_CALLBACKS videoCallbacks{};
        AUDIO_RENDERER_CALLBACKS audioCallbacks{};
        bool pyrowaveRequested = false;
        QString resultMessage;
    };

    void handleSdlUserEvent(const SDL_UserEvent& event);

    void updateDualSenseHapticsControllerTarget();

    // Emit the appropriate error dialog for a connection termination code.
    void displayTerminationError(int errorCode);

    bool validateLaunch(SDL_Window* testWindow);

    void emitLaunchWarning(QString text);

    bool populateDecoderProperties(SDL_Window* window);

    IAudioRenderer* createAudioRenderer(const POPUS_MULTISTREAM_CONFIGURATION opusConfig);

    bool initializeAudioRenderer();

    bool testAudio(int audioConfiguration);

    int getAudioRendererCapabilities(int audioConfiguration);

    void getWindowDimensions(int& x, int& y,
                             int& width, int& height);

    void toggleFullscreen();

    // Qt-based overlay menu
    void showQtOverlayMenu(std::optional<QPoint> pointerGlobalPosition = std::nullopt);
    OverlayMenu::GamepadTrigger overlayMenuGamepadTrigger() const
    {
        return m_OverlayMenuOptions.gamepadTrigger;
    }
    void hideQtOverlayMenu();
    void toggleQtOverlayMenu();
    bool isStreamingWindowVisible() const;
    bool isStreamingWindowFocused() const;
    bool isStreamingWindowMinimized() const;
    void syncQtOverlayWindowsWithSdlWindowState();
    QRect qtOverlayParentGeometry() const;
    QPoint qtOverlayPositionForSdlPoint(int x, int y) const;
#ifdef HAS_QT_SDL_WAYLAND_BRIDGE
    void syncWaylandSdlWindowState();
#endif
    void dispatchQtMenuAction(OverlayMenuPanel::MenuAction action);

    // Overlay menu options integration (sessionoverlaymenu.cpp)
    void reloadOverlayMenuOptions();
    // Applies layout, scale, opacity and Esc
    void applyOverlayMenuOptionsToPanel();
    // Opens at the only independent position override: the user's dragged position.
    bool showQtOverlayMenuAtDraggedPosition(const QRect& parentRect);
    QRect overlayMenuBounds() const;
    QPoint currentOverlayPointerPosition() const;
    bool handleOverlayMenuOptionAction(OverlayMenuPanel::MenuAction action);
    bool handleOverlayMenuOptionPayload(OverlayMenuPanel::MenuAction action,
                                        const QString& payload);
    void setupOverlayMenuShortcut();
    void updateOverlayMenuEdgeTrigger();
    // Until the edge trigger may fire, or -1 when it isn't waiting
    int overlayMenuEdgeTriggerDelayMs() const;
    // Performance overlay integration (sessionstatsoverlay.cpp)
    void setupStatsOverlayShortcuts();
    void createStatsOverlay(OverlayWindowMode windowMode);
    bool handleStatsOverlayMenuAction(OverlayMenuPanel::MenuAction action);
    // Overlay menu Session level (sessionstatsmenu.cpp)
    void setupSessionStatsMenu();
    void updateConnectionMenuInfo();
    void updateLiveMenuState();
    bool handleLiveMenuAction(OverlayMenuPanel::MenuAction action);
    void finishOverlayMenuInput();
    void updateAudioMuteState();
    bool handleOverlayMenuShortcutEvent(const SDL_KeyboardEvent& event);
    std::vector<std::pair<QString, QString>> sessionStatsMenuRows() const;
    void requestRuntimeBitrateChange(int bitrateKbps);
    void startRuntimeBitrateWorker();
    void finishRuntimeBitrateChange(int applied, Uint32 connectionGeneration,
                                    uint64_t abrGeneration);
    void showStreamingToast(const QString& message, int durationMs = 2000);
    void showFileTransferToast(const ClipboardIpc::TransferEvent& event);
    void showFileUploadToast(const ClipboardIpc::TransferEvent& event);
    void showCopiedFilesToast(const ClipboardIpc::TransferEvent& event);
    void registerFileTransferShortcuts();
    void cancelFileTransfers();
    void updateFileTransferMenuState();
    bool handleFileDropEvent(const SDL_Event& event);
    void finishFileDrop();
    void onClipboardHelperLost();
    void processQtOverlayEvents();
    void updateFileMappingMenuState();
    void showFileTransferWindow();
    void updateTransferQueueFromEvent(const ClipboardIpc::TransferEvent& event);
    void restoreCaptureAfterTransferWindow();
    void refreshTransferRemoteList();
    void updateRemoteUsbMenuState();
    // Host actions: Send Keys and Host Commands (sessionhostactions.cpp)
    void registerHostActionShortcuts();
    void updateHostActionsMenuState();
    void dispatchQtMenuPayloadAction(OverlayMenuPanel::MenuAction action, const QString& payload);
    void sendHostKeys(const ShortcutBinding& binding);
    void runHostCommand(const QString& commandId);
    void openHostCommandsMenu();
    bool openFileMappingMountPath();
#ifdef MOONLIGHT_ENABLE_FUNCTION_TESTS
    void restoreCaptureAfterStylusReplayPanel();
#endif
#ifdef Q_OS_WIN32
    void queryDisplayHdrBrightness(const QString& preferredDisplayName,
                                   float& maxNits, float& minNits,
                                   float& maxFullNits, float& sdrWhiteNits);
    float queryDisplaySdrWhiteNits(const QString& displayName, bool logFailures = true);
#endif

    void notifyMouseEmulationMode(bool enabled);

    static
    bool queueTouchpadFrameFlush();

    static
    bool queueCursorVisibilityFlush();

    void updateOptimalWindowDisplayMode();

    void startSessionStatsRecorder();

    void finishSessionStatsRecorder();

    void restoreResolutionMatchOverride();
    void scheduleWindowResolutionMatch();
    void scheduleInitialWindowResolutionMatch(bool awaitingFullscreenEntry);
    bool requestWindowResolutionMatchNow();
    void processWindowResolutionMatch();
    void processLiveResolutionTransaction();
    void handleLiveResolutionFirstFrame(Uint32 generation);
    void handleHostResolutionReport(int width, int height, Uint32 generation);
    void retryFailedLiveResolution(bool reconnect);

    enum class DecoderAvailability {
        None,
        Software,
        Hardware
    };

    static
    DecoderAvailability getDecoderAvailability(SDL_Window* window,
                                               StreamingPreferences::VideoDecoderSelection vds,
                                               int videoFormat, int width, int height, int frameRate);

    static
    bool chooseDecoder(StreamingPreferences::VideoDecoderSelection vds,
                       StreamingPreferences::RendererSelection renderer,
                       SDL_Window* window, int videoFormat, int width, int height,
                       int frameRate, bool enableVsync, bool enableFramePacing,
                       bool enableVideoEnhancement, bool ignoreAspectRatio, bool testOnly,
                       IVideoDecoder*& chosenDecoder);

    // Replaces the decoder in place for tryReconnect(), which cannot wait for the
    // SDL_RENDER_DEVICE_RESET path in exec() to run while it blocks that loop.
    bool rebuildDecoderForReconnect();

    static bool chooseDecoder(StreamingPreferences::VideoDecoderSelection vds,
                              StreamingPreferences::RendererSelection renderer, SDL_Window* window,
                              int videoFormat, int width, int height, int frameRate,
                              bool enableVsync, bool enableVrr, bool enableFramePacing,
                              bool enableVideoEnhancement, bool ignoreAspectRatio, bool testOnly,
                              IVideoDecoder*& chosenDecoder,
                              StreamingPreferences::VrrImplementation vrrImplementation =
                                  StreamingPreferences::VRR_IMPL_FORK,
                              int vrrLatencyMode = StreamingPreferences::VRR_LATENCY_BALANCED,
                              int vrrDisplayRefreshHz = 0, bool smoothVrr = false);

    static
    void clStageStarting(int stage);

    static
    void clStageFailed(int stage, int errorCode);

    static
    void clConnectionTerminated(int errorCode);

    static
    void clLogMessage(const char* format, ...);

    static
    void clRumble(unsigned short controllerNumber, unsigned short lowFreqMotor, unsigned short highFreqMotor);

    static
    void clConnectionStatusUpdate(int connectionStatus);

    static
    void clSetHdrMode(bool enabled, void* hdrMetadata);

    static
    void clRumbleTriggers(uint16_t controllerNumber, uint16_t leftTrigger, uint16_t rightTrigger);

    static
    void clSetMotionEventState(uint16_t controllerNumber, uint8_t motionType, uint16_t reportRateHz);

    static
    void clSetControllerLED(uint16_t controllerNumber, uint8_t r, uint8_t g, uint8_t b);

    static
    void clSetAdaptiveTriggers(uint16_t controllerNumber, uint8_t eventFlags, uint8_t typeLeft, uint8_t typeRight, uint8_t *left, uint8_t *right);

    static
    void clClipboardData(const char* data, int length);

    static
    void clCursorUpdate(const LI_CURSOR_UPDATE* update);

    static
    void clDs5HapticsPcm(const LI_DS5_HAPTICS_PCM_FRAME* frame);

    static void clDs5HapticsState(std::uint16_t controllerNumber, const std::uint8_t* state);

    static
    void clDs5HapticsIrV2(const LI_DS5_HAPTICS_IR_FRAME_V2* frame);

    static void clResolutionChanged(uint32_t width, uint32_t height);

    static
    int arInit(int audioConfiguration,
               const POPUS_MULTISTREAM_CONFIGURATION opusConfig,
               void* arContext, int arFlags);

    static
    void arCleanup();

    static
    void arDecodeAndPlaySample(char* sampleData, int sampleLength);

    static
    int drSetup(int videoFormat, int width, int height, int frameRate, void*, int);

    static
    void drCleanup();

    void startMicrophone();
    void stopMicrophone();

    void startSunshineAbr();
    void stopSunshineAbr();
    void sendSunshineAbrFeedback();
    void startFileMappingUxProbe();
    void processFileMappingUxProbeResult();
    void startFileMappingMount();
    void processFileMappingMountResult();
    void cleanupFileMappingMount();
    void startFileMappingSmokeProbe();
    void refreshRemoteUsbDevices();
    void enumerateRemoteUsb();
    void startRemoteUsb(const QString &deviceId);
    void startConfiguredRemoteUsb(UsbForwarding::TunnelConfig config);
    void stopRemoteUsb();
    void teardownUsbTunnel();

    static
    int drSubmitDecodeUnit(PDECODE_UNIT du);

    StreamingPreferences* m_Preferences;
    bool m_IsFullScreen;
    SupportedVideoFormatList m_SupportedVideoFormats; // Sorted in order of descending priority
    STREAM_CONFIGURATION m_StreamConfig;
    DECODER_RENDERER_CALLBACKS m_VideoCallbacks;
    AUDIO_RENDERER_CALLBACKS m_AudioCallbacks;
    NvComputer* m_Computer;
    NvApp m_App;
    QString m_LaunchDisplayName;
    QString m_ClientDisplayName;
    std::optional<bool> m_LaunchUseVdd;
    SDL_Window* m_Window;
    QStringList m_DroppedPaths;
    bool m_DropInProgress = false;
    // Pending: uploadFiles sent, helper hasn't reported Started yet.
    bool m_FileUploadPending = false;
    bool m_FileUploadActive = false;
    QString m_FileUploadId;
    quint32 m_FileUploadToastTicks = 0;
    // Throttle for the download progress toast, same reason as the upload one.
    quint32 m_FileReceiveToastTicks = 0;
    // Last sample taken for the receive rate and its time, so the toast can show
    // a speed and a remaining time without the helper reporting either.
    qint64 m_FileReceiveSampleMs = 0;
    qint64 m_FileReceiveSampleBytes = -1;
    IVideoDecoder* m_VideoDecoder;
    SDL_mutex* m_DecoderLock;
    bool m_AudioDisabled;
    std::atomic<bool> m_AudioMuted;
    bool m_ManualAudioMuted = false;
    bool m_StreamInputFocused = true;
    Uint32 m_FullScreenFlag;
    QRect m_WindowedBounds;
    bool m_WindowedMaximized = false;
    QQuickWindow* m_QtWindow;
    QWindow* m_WaylandStreamWindow;
    WaylandWindowSnapshot m_WaylandWindowSnapshot;
    bool m_WaylandOverlayShortcutPressed;
    bool m_UnexpectedTermination;
    SdlInputHandler* m_InputHandler;
    int m_MouseEmulationRefCount;
    int m_FlushingWindowEventsRef;
    QStringList m_LaunchWarnings;
    std::atomic<bool> m_ShouldExit;

    // Graceful reconnect state
    std::atomic<bool>
        m_ConnectionInterrupted; // set by clConnectionTerminated for recoverable errors
    std::atomic<bool> m_SuppressConnectionErrorDialog;
    // Set on the decoder thread, read on the connection thread.
    std::atomic<bool> m_HasReceivedVideo;
    std::atomic<int> m_LastTerminationErrorCode;
    RecoveryBudget m_RecoveryBudget;
    std::atomic<bool> m_ConnectionCancel{ false };
    std::atomic<bool> m_ReconnectInProgress{ false };
    std::atomic<bool> m_RestartRecoveryEligible{ false };
    std::atomic<bool> m_ExplicitRestartRecovery{ false };
    std::atomic<bool> m_RecoveryFrameReceived{ false };
    bool m_RecoveryShowToast = false;
    bool m_RestartEligibilityLogged = false;
    QString m_RestartRecoveryFailureText;

    bool m_AsyncConnectionSuccess;
    float m_LastClientSdrWhiteNits;
    int m_PortTestResults;

    int m_ActiveVideoFormat;
    int m_ActiveVideoWidth;
    int m_ActiveVideoHeight;
    int m_ActiveVideoFrameRate;
    std::atomic<Uint32> m_ConnectionGeneration{ 0 };
    std::atomic_bool m_LiveResolutionAwaitingFirstFrame{ false };
    StreamQuality::LiveResolutionTransaction m_LiveResolutionTransaction;
    bool m_HasFailedLiveResolution = false;
    StreamQuality::Settings m_FailedLiveResolution;
    QSize m_FailedLiveResolutionCurrent;
    StreamQuality::Settings m_LiveResolutionTargetSettings;
    QString m_StreamQualityResultMessage;

    // "Match stream resolution to window size" (LI_FF_CLIENT_RESOLUTION_CHANGE)
    struct ResolutionMatchState
    {
        bool hostSupported = false;
        bool streamsDisplay1To1 = false; // Started 1:1, so the host can apply requests
        float hostScaleX = 1; // The host's display-to-stream scale, fixed at stream start
        float hostScaleY = 1;
        bool decoderResetPending = false; // A decoder reset still needs to be queued
        QSize hostDisplaySize;   // Latest display size reported by the host on this connection
        QSize requestedSize;     // Last size requested and not yet reflected in the stream
        Uint32 requestTicks = 0; // When the unanswered request was sent; 0 if none
        Uint32 deadline = 0;     // When a resize has settled; 0 if none pending
        // Skipped while minimized or not 1:1; retried on restore or report
        bool deferred = false;
        bool oneShot = false; // Explicit Match now, independent of the saved automatic preference
        bool explicitOverride = false;
        Uint32 lastAttemptTicks = 0;
    } m_ResolutionMatch;

    // PyroWave is selected and its preflight passed, so it is advertised
    // (see PyrowaveVideoDecoder) with H.264 as the fallback. YUV 4:4:4 is
    // then locked off, and HDR is left to PyroWave's own negotiation.
    bool m_PyrowaveRequested = false;
    bool m_PyrowaveFallbackNoticeShown = false;

    OpusMSDecoder* m_OpusDecoder;
    IAudioRenderer* m_AudioRenderer;
    DualSenseHapticsRenderer* m_DualSenseHapticsRenderer;
    OPUS_MULTISTREAM_CONFIGURATION m_ActiveAudioConfig;
    OPUS_MULTISTREAM_CONFIGURATION m_OriginalAudioConfig;
    int m_AudioSampleCount;
    Uint32 m_DropAudioEndTime;

    Overlay::OverlayManager m_OverlayManager;
    StreamStatsModel m_StatsModel;
    std::vector<std::pair<QString, QString>> m_ConnectionMenuRows;
    bool m_WasCapturedBeforeMenu;  // 菜单打开前鼠标是否处于捕获状态
    std::optional<bool> m_PendingDesktopMouseMode;
    bool m_DeferCaptureRestore;    // 延迟恢复鼠标捕获（全屏切换等）
    bool m_PendingMicToggle;       // 延迟麦克风切换（避免堆损坏）
#ifdef MOONLIGHT_ENABLE_FUNCTION_TESTS
    // Developer-only test harness. All replay/UI behavior lives behind this
    // boundary so production Session code keeps only integration hooks.
    std::unique_ptr<StylusReplayTest> m_StylusReplayTest;
    bool m_WasCapturedBeforeStylusReplayPanel;
#endif
    Uint32 m_LastAbrFeedbackTicks;
    uint64_t m_LastAbrFramesTotal = 0;
    uint64_t m_LastAbrFramesDropped = 0;
    uint64_t m_LastAbrStatsSequence = 0;
    std::shared_ptr<SunshineAbrRuntime> m_AbrRuntime;
    // Runtime bitrate requests coalesce here; a single background worker
    // applies the newest value so HTTP never blocks the stream loop.
    std::atomic_int m_PendingRuntimeBitrateKbps { 0 };
    std::atomic_bool m_RuntimeBitrateInFlight { false };
    std::atomic_int m_LastRuntimeBitrateApplied{ -1 };
    // Stream Quality: the request waiting for the stream loop, and the
    // resolution/FPS this session switched to (sent to the host on resume
    // instead of the preferences). Neither is saved unless asked.
    std::optional<OverlayMenuPanel::StreamQualityRequest> m_PendingStreamQuality;
    std::optional<StreamQuality::Settings> m_StreamQualityOverride;
    bool m_HasExplicitStreamQualityOverride = false;
    OverlayMenuPanel::StreamConfigurationRequest m_RequestedStreamConfiguration;
    std::optional<OverlayMenuPanel::StreamConfigurationRequest> m_PendingStreamConfiguration;
    std::optional<PreparedStreamConfiguration> m_PreparedStreamConfiguration;
    QString m_StreamConfigurationResultMessage;
    OverlayMenuPanel* m_MenuPanel; // Qt-based overlay menu window
    TransferWindow* m_TransferWindow = nullptr;
    TransferQueue* m_TransferQueue = nullptr;
    qint64 m_TransferRateLimit = 0;
    bool m_WasCapturedBeforeTransferWindow = false;
    std::unique_ptr<TransferThrottle> m_TransferUploadThrottle;
    bool m_TransferRemoteListBusy = false;
    // Live download workers keyed by queue id, so Cancel can reach the one it
    // names. Stored as an opaque pointer because the task type is private to
    // session.cpp; the cancel path needs only its two flags.
    QHash<QString, void*> m_TransferTasks;
    OverlayMenuButton* m_MenuButton = nullptr; // Qt-based floating menu button
    bool m_MenuDetached = false;
    std::optional<bool> m_PendingMenuDetached;
    std::optional<bool> m_PendingStatsOverlayDetached;
    OverlayToast* m_Toast;           // Qt-based toast notification
    std::unique_ptr<OverlayStatsController> m_StatsOverlay; // performance overlay
    bool m_WasCapturedBeforeStatsEdit = false;
    HostCommandRunner* m_HostCommandRunner = nullptr; // Foundation Sunshine super commands
    QVector<SuperCmd> m_HostCommands;                 // as last shown in the overlay menu
#ifdef Q_OS_DARWIN
    std::unique_ptr<MacQtEventPumpInputGuard> m_MacQtEventPumpInputGuard;
#endif
    OverlayMenuPanel::FileMappingState m_FileMappingState;
    QString m_FileMappingDetail;
    QString m_FileMappingToast;
    bool m_FileMappingToastPending;
    std::shared_ptr<FileMappingUx::ProbeState> m_FileMappingProbeState;
    std::shared_ptr<FileMappingUx::MountState> m_FileMappingMountState;
    QString m_FileMappingMountPath;
    QString m_FileMappingSessionId;
    Uint32 m_MenuCloseTicks;       // 菜单关闭时间戳（防抖）

    // Overlay menu options, read when the stream starts and after the menu
    // changes them (see reloadOverlayMenuOptions())
    struct OverlayMenuOptions
    {
        bool buttonEnabled = false;
        bool legacyEdgeTrigger = false; // the original immediate edge trigger
        bool edgeTrigger = false;       // resting on edgeZone for edgeDelayMs
        OverlayMenu::EdgeZone edgeZone = OverlayMenu::EdgeZone::Right;
        int edgeDelayMs = OverlayMenu::DefaultEdgeDelayMs;
        bool holdToPeek = false;
        OverlayMenu::GamepadTrigger gamepadTrigger = OverlayMenu::GamepadTrigger::HoldStart;
    };
    OverlayMenuOptions m_OverlayMenuOptions;
    OverlayMenu::EdgeDwell m_MenuEdgeDwell;
    bool m_MenuPeeking = false; // opened by holding its shortcut
    void stopClipboardHelper();
    std::mutex m_ClipboardHelperMutex;
    class ClipboardHelperClient*
        m_ClipboardHelper; // Protected from receive callbacks by m_ClipboardHelperMutex
    std::mutex m_CursorUpdateMutex;
    std::shared_ptr<RemoteCursorUpdate> m_PendingCursorUpdate;
    bool m_CursorUpdateEventQueued = false;
    bool m_VrrRangeWarningShown = false; // VRR toast shown once per session
    int m_VrrPresentCapFps = -1;         // for the stats overlay; -1 while VRR is off
    /* USB forwarding: one reverse tunnel per forwarded device, owned by this
     * session. m_RemoteUsbDevices mirrors the bound-device list from
     * UsbForwardingBackend and feeds the overlay menu. On macOS the local
     * USB/IP server (moonlight-usbd serve) is spawned per session and torn
     * down together with the tunnel. */
    UsbForwarding::Tunnel *m_UsbTunnel = nullptr;
    class UsbForwardingLocalServer* m_UsbLocalServer = nullptr;
    quint64 m_UsbCapabilityGeneration = 0;
    bool m_UsbCapabilityPending = false;
    std::vector<OverlayMenuPanel::RemoteUsbDevice> m_RemoteUsbDevices;
    OverlayMenuPanel::RemoteUsbState m_RemoteUsbState =
        OverlayMenuPanel::RemoteUsbState::Unavailable;
    QString m_RemoteUsbActiveDeviceId;
    QString m_RemoteUsbDetail;
    // Declared after m_StatsModel, which it reads until destroyed
    std::unique_ptr<SessionStatsRecorder> m_StatsRecorder;
    SessionSummary m_SessionSummary;

    static CONNECTION_LISTENER_CALLBACKS k_ConnCallbacks;
    static Session* s_ActiveSession;
    static QSemaphore s_ActiveSessionSemaphore;
#ifndef STEAM_LINK
    MicStream* m_MicStream;
#else
    void* m_MicStream;
#endif
};
