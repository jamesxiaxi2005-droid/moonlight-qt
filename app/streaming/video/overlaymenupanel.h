#pragma once

#include "overlayrasterwindow.h"
#include <QPainter>
#include <QMouseEvent>
#include <QWheelEvent>
#include <QPoint>
#include <QSize>
#include <QFont>
#include <QIcon>
#include <QHash>
#include <QSurfaceFormat>
#include <QElapsedTimer>
#include <QTimer>
#include <QPropertyAnimation>
#include <QVariantAnimation>
#include <functional>
#include <optional>
#include <utility>
#include <vector>

#include "streaming/input/gamepadglyphs.h"
#include "streaming/input/shortcuts.h"
#include "overlaymenugeometry.h"
#include "overlaystatspreset.h"
#include "overlaywindowpolicy.h"

/**
 * OverlayMenuPanel - Tabbed, multi-level Qt overlay menu for streaming sessions.
 *
 * Rendered by OS compositor (DWM), completely independent of the
 * D3D11/SDL/EGL video rendering pipeline.
 *
 * Menu structure:
 *   Tab bar:     Quick | Stream | Display | Input | Host | Session. Each top-level entry
 *                is filed into a tab by tabForAction() (one table, keyed by
 *                MenuAction). Tabs without entries are hidden, and the last
 *                tab is remembered for the panel's lifetime (one session).
 *   Tab roots:   one MenuLevel per visible tab, holding that tab's entries.
 *   Sub-levels:  Bitrate (scrubber + presets), Menu Position, USB Devices
 *                (when enabled), Performance Overlay, Send Keys, Host Commands
 *                (Foundation Sunshine only), Stream Quality (resolution / FPS
 *                presets), gear settings/shortcuts/Quick pins. Session facts
 *                and live totals are inline. A sub-level records the
 *                action of the entry that opens it (MenuLevel::openAction)
 *                and is looked up by it; no level has a fixed index.
 *
 * Navigation: mouse (tabs, rows, back/close), gamepad (LB/RB tabs, D-pad
 * move, A select, B back/close) and keyboard (handleNavigationKey()).
 * Look and placement follow the OverlayMenu options (overlaymenugeometry.h):
 * setStyle() picks the layout (Compact, Comfortable, or Side panel with the
 * tabs as a vertical rail), the scale and the opacity; showWithPlacement()
 * opens it centered, at the cursor, at an edge or corner, as a full-height
 * side panel, or where it was last dragged by its title bar. The panel widens
 * so that no title or label is cut off.
 * Sub-level navigation uses a title bar with back button (◂ Title); back
 * returns to the tab the sub-level was opened from.
 * Square industrial theme matching Theme.qml, with hard shadows and brand accents.
 */
class OverlayMenuPanel : public OverlayRasterWindow
{
    Q_OBJECT
public:
    enum class MenuAction
    {
        // Quick actions (keyboard shortcuts)
        Quit,
        QuitAndExit,
        ToggleFullScreen,
        OpenWindowMode,
        SetWindowModeWindowed,
        SetWindowModeBorderless,
        SetWindowModeFullscreen,
        ToggleStatsOverlay,
        ToggleMouseMode,
        ToggleCursorHide,
        ToggleMinimize,
        UngrabInput,
        PasteText,
        TogglePointerRegionLock,
        ShowHostFiles,
        OpenFileTransfer,
        SelectRemoteUsbDevice,
        ReleaseRemoteUsbDevice,
        // Microphone
        ToggleMicrophone,
        // Gamepad mouse emulation
        ToggleGamepadMouse,
        // Set bitrate to the kbps value carried in MenuItem::payload.
        // Handled inside the panel (slider row + presets); never dispatched.
        SetBitrate,
        SetMenuPlacementTop,
        SetMenuPlacementRight,
        SetMenuPlacementLeft,
        SetMenuPlacementButton,
        SetMenuPlacementDisabled,
        // Performance overlay (OverlayStatsController). OpenStatsOverlay marks
        // the submenu entry; it is never dispatched.
        OpenStatsOverlay,
        OpenStatsOpacity,
        SetStatsPresetOff,
        SetStatsPresetMinimal,
        SetStatsPresetCompact,
        SetStatsPresetDetailed,
        SetStatsPresetCustom,
        EditStatsOverlayPosition,
        ToggleStatsOverlayDetached,
        SetStatsOpacity,
        ToggleMenuDetached,
        // Host actions. The Open* values tag the SubMenu rows of their levels;
        // the others carry their target in MenuItem::payload and are delivered
        // through the payload action callback.
        OpenSendKeys,
        OpenHostCommands,
        SendHostKeys,   // payload: HostKeys payload ("special:<id>" or "keys:<combo>")
        RunHostCommand, // payload: Foundation Sunshine super command id
                        // Tags of the top-level SubMenu entries for the fixed sub-levels.
                        // Never dispatched.
        OpenBitrate,
        OpenMenuPosition,
        OpenRemoteUsbDevices,
        // Stream quality. OpenStreamQuality tags the level's SubMenu row; the
        // Select* rows carry "WxH" / FPS in MenuItem::payload and only change
        // the pending choice. Apply/Save go out through the quality callback.
        OpenStreamQuality,
        SelectStreamResolution,
        SelectStreamFps,
        ApplyStreamQuality,
        SaveStreamQualityAsDefault,
        RetryLiveResolution,
        ReconnectStreamQuality,
        // Live session totals (SessionStatsProvider). Marks the submenu entry
        // and its read-only rows; never dispatched.
        OpenSessionStats,
        // Menu Layout level: layout rows, and scale rows carrying the percent
        // in MenuItem::payload. OpenMenuLayout tags its entry; never dispatched.
        OpenMenuLayout,
        SetMenuLayoutCompact,
        SetMenuLayoutComfortable,
        SetMenuLayoutSidePanel,
        SetMenuScale,
#ifdef MOONLIGHT_ENABLE_FUNCTION_TESTS
        OpenStylusReplayPanel,
#endif
        ToggleKeyboardGrab,
        CycleOverlayPreset,
        CancelFileTransfer,
        OpenMouseMode,
        SetMouseModeGame,
        SetMouseModeDesktop,
        ToggleAudioMute,
        ToggleMuteOnFocusLoss,
        ToggleResolutionMatch,
        MatchResolutionNow,
        OpenMenuSettings,
        OpenShortcuts,
        OpenShortcutAction,
        CaptureShortcut,
        ClearShortcut,
        ResetShortcut,
        OpenQuickPins,
        ToggleQuickPin,
        ToggleRightAltRelease,
        OpenStreamConfiguration,
        SelectStreamCodec,
        SelectStreamHdr,
        SelectStreamAudio,
        ApplyStreamConfiguration,
        SelectNextStreamCodec,
        MenuActionMax
    };

    // Tabs of the top level, in display order. Count is not a tab.
    enum class MenuTab
    {
        Quick,
        Stream,
        Display,
        Input,
        Host,
        Session,
        Count
    };

    // Tab a top-level entry belongs to (see the table in the .cpp).
    static MenuTab tabForAction(MenuAction action);
    static QString tabTitle(MenuTab tab);

    enum class FileMappingState {
        Unknown,
        Checking,
        Unavailable,
        Available,
        Mounting,
        Open,
        Error
    };

    enum class RemoteUsbState {
        Unavailable,
        Discovering,
        Available,
        Opening,
        Open,
        Stopping,
        Error
    };

    struct RemoteUsbDevice {
        QString id;
        QString label;
        QString detail;
        bool supported = true;
    };

    // A row in the "Send Keys" level
    struct SendKeyItem
    {
        QString label;
        QString detail;  // key combination text
        QString payload; // passed back with MenuAction::SendHostKeys
    };

    // A Foundation Sunshine super command of the running app
    struct HostCommandItem
    {
        QString id;
        QString name;
    };

    enum class MenuItemType
    {
        Action,  // dispatch action + close menu
        SubMenu, // navigate to sub-level
        Toggle,  // dispatch action, owner pushes state, keep menu open
        Back,    // navigate back to top level
        Slider,  // in-row value scrubber (drag/wheel/gamepad); keeps menu open
        Header,
        Info,
    };

    using ActionCallback = std::function<void(MenuAction)>;
    using CloseCallback  = std::function<void()>;
    using RemoteUsbDeviceCallback = std::function<void(const QString&)>;
    using RemoteUsbReleaseCallback = std::function<void()>;
    // Fired when a bitrate adjustment settles (debounced while scrubbing,
    // immediate for preset taps). The value is in kbps.
    using BitrateChangeCallback = std::function<void(int)>;
    // Fired for actions that carry a payload (SendHostKeys, RunHostCommand).
    // The menu closes first, like for any other action.
    using PayloadActionCallback = std::function<void(MenuAction, const QString&)>;

    // What the stream runs at, and the client display, for the Stream
    // Quality level's presets.
    struct StreamQualityState
    {
        QSize resolution;
        int fps = 0;
        QSize nativeResolution;
        int displayHz = 0;
        bool hostSupportsLiveResolution = false;
        QSize hostDisplaySize;
        bool resolutionOperationBusy = false;
        bool liveRequestPending = false;
        QSize pendingResolution;
        QString resultMessage;
        bool canRetryLiveResolution = false;
        bool retryLiveResolutionEnabled = false;
        bool canReconnectStreamQuality = false;
        QSize failedResolution;
        int failedFps = 0;
    };
    // A requested resolution/FPS. saveAsDefault also stores it in the
    // streaming preferences; otherwise it lasts for this session only.
    struct StreamQualityRequest
    {
        QSize resolution;
        int fps = 0;
        bool saveAsDefault = false;
        bool forceReconnect = false;
        bool forceLive = false;
    };
    using StreamQualityCallback = std::function<void(const StreamQualityRequest&)>;

    struct StreamConfigurationState
    {
        QString currentCodec;
        QString currentHdr;
        QString currentAudio;
        int requestedCodec = 0;
        int requestedHdrMode = 0; // 0=off, 1=PQ, 2=HLG
        int requestedAudioConfig = 0;
        bool pending = false;
        bool busy = false;
        int pendingCodec = 0;
        int pendingHdrMode = 0;
        int pendingAudioConfig = 0;
        bool pyrowaveSelected = false;
        bool pyrowaveAvailable = false;
        int nextStreamCodec = 0;
        QString resultMessage;
    };
    struct StreamConfigurationRequest
    {
        int codec = 0;
        int hdrMode = 0;
        int audioConfig = 0;
    };
    using StreamConfigurationCallback = std::function<void(const StreamConfigurationRequest&)>;

    explicit OverlayMenuPanel(QWindow* parent = nullptr,
                              OverlayWindowMode windowMode = OverlayWindowMode::Detached);
    ~OverlayMenuPanel() override;

    void setActionCallback(ActionCallback cb) { m_ActionCallback = cb; }
    void setCloseCallback(CloseCallback cb)   { m_CloseCallback = cb; }
    void setRemoteUsbDeviceCallback(RemoteUsbDeviceCallback cb) {
        m_RemoteUsbDeviceCallback = std::move(cb);
    }
    void setRemoteUsbReleaseCallback(RemoteUsbReleaseCallback cb) {
        m_RemoteUsbReleaseCallback = std::move(cb);
    }
    void setBitrateChangeCallback(BitrateChangeCallback cb) {
        m_BitrateChangeCallback = std::move(cb);
    }
    void setPayloadActionCallback(PayloadActionCallback cb)
    {
        m_PayloadActionCallback = std::move(cb);
    }
    void setStreamQualityCallback(StreamQualityCallback cb)
    {
        m_StreamQualityCallback = std::move(cb);
    }
    void setStreamConfigurationCallback(StreamConfigurationCallback cb)
    {
        m_StreamConfigurationCallback = std::move(cb);
    }

    // Inline rows (label, value) on Session. Polled when shown and about once
    // a second while that tab is shown; keep the row count fixed.
    using SessionStatsProvider = std::function<std::vector<std::pair<QString, QString>>()>;
    void setSessionStatsProvider(SessionStatsProvider provider);

    // Human-readable bitrate label shared with toast/log formatting.
    static QString formatBitrateKbps(int kbps);

    // Shortcut action (see ShortcutActions) behind a quick action, or empty.
    // The session triggers these through the input handler's dispatcher.
    static QString shortcutActionId(MenuAction action, const QString& payload = {});
    void setShortcutProfileCallback(std::function<void(const ShortcutProfile&)> callback)
    {
        m_ShortcutProfileCallback = std::move(callback);
    }

    // Position the panel at the right edge of the given Qt logical parent rect.
    void showAtRightEdge(int parentX, int parentY, int parentW, int parentH,
                         std::optional<QPoint> pointerGlobalPosition = std::nullopt);

    // Position the panel at the left edge of the given Qt logical parent rect.
    void showAtLeftEdge(int parentX, int parentY, int parentW, int parentH,
                        std::optional<QPoint> pointerGlobalPosition = std::nullopt);

    // Position the panel at the top edge of the given Qt logical parent rect.
    void showAtTopEdge(int parentX, int parentY, int parentW, int parentH,
                       std::optional<QPoint> pointerGlobalPosition = std::nullopt);

    // Position the panel at a specific point in the parent rect's coordinate space.
    void showAtCursor(int parentX, int parentY, int parentW, int parentH,
                      const QPoint& cursorPosition);

    // Opens at one of the placement options; Auto is the showAt*() functions'
    // job. pointerPosition is used by Cursor, draggedPosition by Dragged.
    void showWithPlacement(OverlayMenu::Placement placement, int parentX, int parentY, int parentW,
                           int parentH, std::optional<QPoint> pointerPosition,
                           std::optional<QPointF> draggedPosition);

    // Layout, scale (40-150%) and opacity (40-100%) of the panel
    void setStyle(OverlayMenu::Layout layout, int scalePercent, int opacityPercent);
    OverlayMenu::Layout menuLayout() const { return m_Layout; }
    // The chosen scale; tall levels scroll without reducing typography.
    int scalePercent() const { return qRound(m_RequestedScale * 100); }
    int opacityPercent() const { return qRound(m_PanelOpacity * 100); }
    void setPointerEditMode(bool enabled);
    bool isEditing() const { return m_Editing; }
    void setStyleEditedCallback(std::function<void(int, int)> callback)
    {
        m_StyleEditedCallback = std::move(callback);
    }

    // The panel without its shadow margin, in the parent's coordinates
    QRect contentGeometry() const;

    // What Escape and the gamepad's B do; Backspace always goes back
    void setEscapeAction(OverlayMenu::EscapeAction action) { m_EscapeAction = action; }

    // Fired when the user lets go of the title bar after dragging the panel,
    // with its position as OverlayMenu::normalizedPosition() of the stream
    using DragFinishedCallback = std::function<void(const QPointF&)>;
    void setDragFinishedCallback(DragFinishedCallback cb)
    {
        m_DragFinishedCallback = std::move(cb);
    }

    // Whether the user did anything in the menu since it opened (hold to
    // peek keeps such a menu open when the key comes up)
    bool hasUserInteracted() const { return m_UserInteracted; }

    // Texts that don't fit their space, on every level: titles, tabs, labels
    // and details. Empty unless the stream is too small for the panel to widen.
    QStringList clippedTexts() const;

    void closeMenu();
    void ignoreOpeningClickAt(const QPoint& parentPosition);
    void dismissOnOutsideClick(const QPoint& parentPosition);
    bool isMenuVisible() const { return m_Visible; }
    bool isClosing() const { return m_Closing; }
    bool needsEventProcessing() const { return m_Visible || m_Closing; }
    bool isDetached() const { return m_Detached; }
    std::optional<QPoint> detachedPosition() const { return m_DetachedPosition; }
    void setDetached(bool detached);

    enum class WindowMode
    {
        Windowed,
        Borderless,
        Fullscreen
    };
    static std::optional<WindowMode> windowModeForAction(MenuAction action);
    void updateWindowModeState(WindowMode current, bool windowed, bool borderless, bool fullscreen);

    // Update dynamic state before showing the menu
    void updateMicrophoneState(bool enabled);
    // Session owns these snapshots, including desired mouse mode while the
    // menu is open. Commands notify synchronously; only Session applies capture.
    void updateInputState(bool desktopMode, bool capturedBeforeMenu, bool cursorVisible,
                          bool regionLock, bool systemKeyCapture);
    void updateAudioState(bool manuallyMuted, bool muteOnFocusLoss);
    void updateResolutionMatchState(bool hostSupported, bool automatic, bool fullscreen,
                                    bool canMatchNow, bool pausedByOverride = false);
    void setConnectionInfo(std::vector<std::pair<QString, QString>> facts);
    void updateBitrateState(int bitrateKbps);
    void updateMenuPositionState(MenuAction activePlacementAction);
    // Marks the active layout and scale in the Menu Layout level
    void updateMenuStyleState();

    static std::optional<OverlayMenu::Layout> layoutForAction(MenuAction action);
    // Marks the active performance overlay preset. canEditPosition is false
    // where the overlay falls back to the in-renderer text.
    void updateStatsOverlayState(StatsOverlay::Preset preset, bool canEditPosition, bool detached,
                                 int opacityPercent);
    void updateMenuAttachmentState(bool detached);

    // Overlay preset behind a SetStatsPreset* action
    static std::optional<StatsOverlay::Preset> statsPresetForAction(MenuAction action);
    // Resets the pending Stream Quality choice to what the stream runs at.
    void updateStreamQualityState(const StreamQualityState& state);
    void updateStreamConfigurationState(const StreamConfigurationState& state);
    void updateGamepadMouseState(bool enabled);
    void updateFileMappingState(FileMappingState state, const QString& detail);
    // Enables Cancel Sending Files while files are on their way to the host.
    void updateFileTransferState(bool active);
    void updateRemoteUsbState(bool available,
                              RemoteUsbState state,
                              std::vector<RemoteUsbDevice> devices,
                              const QString& activeDeviceId,
                              const QString& detail);
    // "Send Keys" level: built-in special keys, then the user's key macros
    void updateSendKeys(std::vector<SendKeyItem> specialKeys, std::vector<SendKeyItem> macros);
    // "Host Commands" level, shown only when the host supports super commands
    // (Foundation Sunshine). An empty list shows a setup hint instead.
    void updateHostCommands(bool supported, std::vector<HostCommandItem> commands);
    // Opens the Host Commands level of the visible menu. Returns false when
    // the menu is hidden or the host has no super command support.
    bool showHostCommandsLevel();
    // Opens the Send Keys level of the visible menu. Returns false when the
    // menu is hidden.
    bool showSendKeysLevel();
    // 手柄在位状态、UI 风格、swapFaceButtons 与退出组合键 glyph 文案：菜单
    // 打开前由 Session 推送，任一变化即重建菜单级（手柄专属条目与按键提示
    // 跟着变）
    void setGamepadHints(bool has, GamepadUiStyle style, bool swapFaceButtons,
                         const QString& quitComboGlyphs)
    {
        if (m_HasGamepads != has || m_GamepadUiStyle != style ||
            m_SwapFaceButtons != swapFaceButtons || m_QuitComboGlyphs != quitComboGlyphs) {
            m_HasGamepads = has;
            m_GamepadUiStyle = style;
            m_SwapFaceButtons = swapFaceButtons;
            m_QuitComboGlyphs = quitComboGlyphs;
            buildMenuLevels();
        }
    }

    // Visible tabs in display order, and the one shown (or that a sub-level
    // was opened from).
    std::vector<MenuTab> visibleTabs() const;
    MenuTab currentTab() const;
    bool isAtTabRoot() const { return isTabRootLevel(m_CurrentLevel); }
    // Shows the root of a tab of the visible menu. Returns false when the
    // menu is hidden or the tab has no entries.
    bool showTab(MenuTab tab);
    // Opens the sub-level behind a top-level entry (an Open* action) of the
    // visible menu; back returns to the entry's tab. Returns false when the
    // menu is hidden or the level doesn't exist.
    bool showLevel(MenuAction openAction);
    // Layout queries, in window coordinates, so callers and tests can find
    // rows and tabs by identity instead of by pixel offsets.
    // Row of the shown level with this action (and payload, when given), or -1.
    int rowOfAction(MenuAction action, const QString& payload = QString()) const;
    QStringList menuShortcutActions() const;
    QString rowDetail(int row) const;
    QRect rowGeometry(int row) const;
    QRect tabGeometry(MenuTab tab) const; // empty when the tab is hidden
    QRect gearGeometry() const;
    QRect bitrateTrackGeometry(int row = 0) const;
    QRect rowViewportGeometry() const;
    bool rowEnabled(int row) const;
    bool rowToggleState(int row) const;
    int focusedRow() const { return m_HoveredIndex; }
    int effectiveScalePercent() const { return qRound(m_Scale * 100); }
    void ensureRowVisible(int row);
    QImage renderImage();

    // Gamepad navigation
    void gamepadMoveUp();
    void gamepadMoveDown();
    void gamepadSelect();
    void gamepadBack();
    // Step the focused slider row (DPAD left/right); direction is -1 or +1.
    // Rapid consecutive presses accelerate the step size.
    void gamepadAdjustSlider(int direction);
    // Previous (-1) or next (+1) visible tab, wrapping (LB/RB)
    void gamepadSwitchTab(int direction);
    // D-pad left/right: drives the level's slider row if it has one, else
    // switches tabs on a tab root.
    void gamepadMoveHorizontal(int direction);
    // Keyboard navigation with Qt key codes: arrows move (left/right like
    // the D-pad), Tab/Shift+Tab and PageUp/PageDown switch tabs,
    // Enter/Space select, Backspace/Escape go back. Returns false for keys
    // that are not menu keys, or when the menu is hidden.
    bool handleNavigationKey(int key, Qt::KeyboardModifiers modifiers = Qt::NoModifier);
    bool isCapturingShortcut() const
    {
        return m_Visible && (m_CaptureShortcutSlot >= 0 || !m_ShortcutCapturedKeys.isEmpty());
    }
    // Forward both SDL halves while isCapturingShortcut() is true, including
    // key-ups after a binding is saved (the query drains captured keys).
    // Uses ShortcutKeys/SDL2 IDs, not a platform-native scan code.
    // Qt navigation needs no native handle.
    bool handleShortcutKey(int scancode, Qt::KeyboardModifiers modifiers, bool pressed);

protected:
    void paintOverlay(QPainter& painter) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;

private:
    struct MenuItem {
        QString      label;
        QString      detail;       // shortcut key, status text, or "✓"
        MenuItemType type;
        MenuAction   action;
        int          targetLevel;  // for SubMenu: which level to navigate to
        bool         enabled;
        bool         toggleState;  // for Toggle: current on/off state
        bool         separatorAfter; // draw group separator after this item
        QString      payload;      // opaque action payload; never rendered

        MenuItem(QString label,
                 QString detail,
                 MenuItemType type,
                 MenuAction action,
                 int targetLevel,
                 bool enabled,
                 bool toggleState,
                 bool separatorAfter,
                 QString payload = {})
            : label(std::move(label)),
              detail(std::move(detail)),
              type(type),
              action(action),
              targetLevel(targetLevel),
              enabled(enabled),
              toggleState(toggleState),
              separatorAfter(separatorAfter),
              payload(std::move(payload))
        {
        }
    };

    struct MenuLevel {
        QString              title;
        std::vector<MenuItem> items;
        // Tab roots carry their tab; sub-levels the action of their entry
        std::optional<MenuTab> tab;
        MenuAction openAction = MenuAction::MenuActionMax;
    };

    enum class AnchorMode
    {
        RightEdge,
        LeftEdge,
        TopEdge,
        AtCursor,
        Placed
    };

    // Hit zones inside the slider row (local coordinates).
    enum class SliderZone { None, Minus, Track, Plus };

    struct SliderRowRects {
        QRect value;
        QRect track;
        QRect minus;
        QRect plus;
    };

    void buildMenuLevels();
    void applyOwnedState();
    void syncQuick();
    void moveFocus(int direction);
    bool focusable(const MenuItem& item) const;
    void activateItem(MenuItem item);
    bool handleEditorItem(const MenuItem& item);
    void rebuildShortcutEditor();
    void saveShortcutCandidate(const ShortcutProfile& candidate, int slot);
    int viewportHeight() const;
    void applyMetrics();
    // Unscaled width the content needs so that nothing is cut off
    int requiredMenuWidth() const;
    QString gamepadHintText() const;
    int gamepadHintWidth() const; // 0 without gamepads
    int menuHeight() const;
    QStringList releaseDetailLines(const MenuItem& item, int availableWidth) const;
    int rowHeight(const MenuItem& item) const;
    int rowTop(int row) const;
    int rowsHeight(const MenuLevel& level) const;
    // Left edge of the rows: right of the tab rail in the Side panel layout
    int rowsLeft() const { return m_Layout == OverlayMenu::Layout::SidePanel ? m_RailWidth : 0; }
    int rowsWidth() const { return m_MenuWidth - rowsLeft(); }
    // Window position (logical pixels) to unscaled layout coordinates
    QPoint layoutPosition(const QPointF& windowPosition) const;
    QPoint parentPosition(QMouseEvent* event) const;
    QPoint slideVector() const;
    void goBack(); // up one level, or close from a tab
    void finishTitleDrag();
    Qt::Edges editEdgesAt(const QPoint& parentPosition) const;
    void resizeForEditing(const QPoint& parentPosition);
    void saveEditedStyle();
    void applyStatsOverlayState();
    void applyMenuAttachmentState();
    QString shortcutDetail(MenuAction action, const QString& payload = {}) const;
    QString displayDetail(const MenuItem& item) const;
    void refreshShortcuts();
    MenuLevel buildStreamQualityLevel() const;
    bool handleStreamQualityItem(const MenuItem& item); // true when consumed
    MenuLevel buildStreamConfigurationLevel() const;
    bool handleStreamConfigurationItem(const MenuItem& item); // true when consumed
    void navigateToLevel(int level);
    // Tab roots and sub-levels, looked up by identity
    bool isTabRootLevel(int level) const;
    int tabRootLevel() const; // root of m_CurrentTab, or the first visible tab
    int levelForOpenAction(MenuAction action) const; // -1 when absent
    // Points the level's SubMenu rows at the levels of their Open* actions
    void linkSubMenuRows(MenuLevel& level) const;
    MenuItem* findRootItem(MenuAction action);
    void showTabLevel(int level, int direction); // direction: slide, 0 for none
    int contentTop() const { return m_TitleHeight + m_TabBarHeight + m_Padding; }
    int railTabHeight() const;
    QRect tabRect(int visibleIndex, int contentWidth) const;
    void repositionWindow();
    void showInternal(); // shared show logic after geometry is set
    void beginInteraction();
    void forceRepaint();     // synchronous repaint (requestUpdate is async on Windows)
    int  itemAtPos(const QPoint& pos) const;
    void dispatchActionItem(const MenuItem& item);

    // --- Bitrate slider row ---
    SliderRowRects sliderRowRects(int contentWidth, int itemY) const;
    SliderZone sliderZoneAt(const QPoint& localPos, int rowIdx) const;
    double bitrateFraction() const;                 // m_BitrateKbps on the segmented scale, 0..1
    void setBitrateFromFraction(double fraction);   // inverse of bitrateFraction()
    void setBitrateKbps(int bitrateKbps);           // clamp + refresh + schedule commit
    void adjustBitrateStep(int direction, int multiplier);
    void selectBitratePreset(const MenuItem& item); // snap to preset + commit now
    void commitBitrateNow();                        // flush pending change to callback
    void refreshBitrateDetails();                   // level-0 detail + preset checkmarks

    // Index of the performance overlay level, refreshed on every build
    // from levelForOpenAction().
    int m_StatsOverlayLevel = -1;
    WindowMode m_StreamWindowMode = WindowMode::Windowed;
    bool m_CanWindowed = true, m_CanBorderless = true, m_CanFullscreen = true;
    int m_StatsOpacityLevel = -1;
    StatsOverlay::Preset m_StatsOverlayPreset = StatsOverlay::Preset::Off;
    bool m_StatsOverlayEditable = true;
    bool m_StatsOverlayDetached = false;
    int m_StatsOverlayOpacityPercent = StatsOverlay::DefaultOpacityPercent;

    // Session level (live totals), found by MenuAction::OpenSessionStats on
    // every build. Its rows are refreshed while it is shown.
    void refreshSessionStats();
    int m_SessionStatsLevel = -1;
    SessionStatsProvider m_SessionStatsProvider;
    std::vector<std::pair<QString, QString>> m_ConnectionInfo;
    QTimer m_SessionStatsTimer;

    std::vector<MenuLevel> m_MenuLevels;
    std::vector<MenuItem> m_PinCatalog;
    QStringList m_QuickPins;
    bool m_DesktopMode = false, m_CapturedBeforeMenu = false, m_CursorVisible = true;
    bool m_RegionLock = false, m_SystemKeyCapture = false;
    bool m_ManuallyMuted = false, m_MuteOnFocusLoss = false;
    bool m_MicrophoneEnabled = false, m_GamepadMouseEnabled = false;
    bool m_MatchSupported = false, m_AutomaticMatch = false;
    bool m_MatchFullscreen = false, m_CanMatchNow = false, m_MatchPausedByOverride = false;
    QTimer m_QuitConfirmTimer;
    QString m_EditingShortcut;
    int m_CaptureShortcutSlot = -1;
    QString m_ShortcutError;
    ModifierKeyRecorder m_ShortcutModifierRecorder{ true };
    QSet<int> m_ShortcutCapturedKeys;
    struct BackLocation
    {
        MenuAction openAction;
        MenuAction focusAction;
        QString payload;
        int focusCode;
    };
    std::vector<BackLocation> m_BackStack;
    int m_ScrollOffset = 0;
    // Level indices of the visible tab roots, in display order
    std::vector<int> m_TabLevels;
    // Last chosen tab; survives rebuilds, closes and reopens
    MenuTab m_CurrentTab = MenuTab::Quick;
    int  m_CurrentLevel;
    int  m_HoveredIndex;
    bool m_Visible;
    bool m_HasGamepads;
    GamepadUiStyle m_GamepadUiStyle;
    bool m_SwapFaceButtons;
    QString m_QuitComboGlyphs;
    ShortcutProfile m_ShortcutProfile;
    QTimer m_ShortcutRefreshTimer;
    std::function<void(const ShortcutProfile&)> m_ShortcutProfileCallback;
    FileMappingState m_FileMappingState;
    QString m_FileMappingDetail;
    bool m_FileTransferActive = false;
    bool m_RemoteUsbAvailable;
    bool m_RemoteUsbNeedsActivation = false;
    RemoteUsbState m_RemoteUsbState;
    std::vector<RemoteUsbDevice> m_RemoteUsbDevices;
    QString m_RemoteUsbActiveDeviceId;
    QString m_RemoteUsbDetail;
    std::vector<SendKeyItem> m_SpecialKeyItems;
    std::vector<SendKeyItem> m_KeyMacroItems;
    bool m_HostCommandsSupported = false;
    std::vector<HostCommandItem> m_HostCommands;
    // Indices of the host action levels in m_MenuLevels, -1 when absent
    int m_SendKeysLevel = -1;
    int m_HostCommandsLevel = -1;

    ActionCallback m_ActionCallback;
    CloseCallback  m_CloseCallback;
    RemoteUsbDeviceCallback m_RemoteUsbDeviceCallback;
    RemoteUsbReleaseCallback m_RemoteUsbReleaseCallback;
    BitrateChangeCallback m_BitrateChangeCallback;
    PayloadActionCallback m_PayloadActionCallback;
    StreamQualityCallback m_StreamQualityCallback;
    StreamConfigurationCallback m_StreamConfigurationCallback;

    // Stream Quality level: running state, the pending choice, and the level
    // index in m_MenuLevels, refreshed on every build from levelForOpenAction().
    StreamQualityState m_StreamQuality;
    QSize m_PendingStreamResolution;
    int m_PendingStreamFps = 0;
    int m_StreamQualityLevel = -1;
    StreamConfigurationState m_StreamConfiguration;
    int m_PendingCodec = 0;
    int m_PendingHdrMode = 0;
    int m_PendingAudioConfig = 0;
    bool m_HasStreamConfigurationState = false;

    // Last updateMenuPositionState() choice, re-applied after a rebuild
    std::optional<MenuAction> m_ActivePlacementAction;

    // Bitrate slider state. m_BitrateKbps is the on-screen value;
    // m_CommittedBitrateKbps is the last value sent to the callback.
    int m_BitrateKbps = 10000;
    int m_CommittedBitrateKbps = 10000;
    QTimer m_BitrateCommitTimer;      // debounces callback while scrubbing
    bool m_SliderDragging = false;    // pointer is scrubbing the track
    SliderZone m_SliderPressedZone = SliderZone::None;
    SliderZone m_SliderHotZone = SliderZone::None;
    qreal m_WheelAccum = 0.0;         // high-resolution wheel accumulation
    QElapsedTimer m_SliderAdjustClock; // gamepad repeat acceleration window
    int m_SliderAdjustStreak = 0;

    // Parent rect in the panel's coordinate space. This is global for detached
    // desktop windows and parent-local for native Wayland child surfaces.
    int m_ParentX, m_ParentY, m_ParentW, m_ParentH;
    QWindow* m_OriginalParent;
    OverlayWindowMode m_OriginalWindowMode;
    OverlayWindowMode m_WindowMode;
    bool m_Detached = false;
    bool m_MenuDetached = false;
    std::optional<QPoint> m_DetachedPosition;

    // Layout constants (logical units before m_Scale; Qt 6 handles DPI).
    // applyMetrics() sets them for the layout; m_MenuWidth is widened to fit
    // the content in repositionWindow().
    int m_ItemHeight;
    int m_Padding;
    int m_MenuWidth;
    int m_BaseMenuWidth;
    int m_ShadowMargin;
    int m_TitleHeight;
    int m_IconAreaWidth;
    int m_TabBarHeight; // 0 in the Side panel layout
    int m_RailWidth = 0;

    OverlayMenu::Layout m_Layout = OverlayMenu::Layout::Compact;
    qreal m_RequestedScale = 1.0;
    qreal m_Scale = 1.0; // in effect, see repositionWindow()
    qreal m_PanelOpacity = 1.0;
    OverlayMenu::EscapeAction m_EscapeAction = OverlayMenu::EscapeAction::Back;
    OverlayMenu::Placement m_Placement = OverlayMenu::Placement::Auto;
    std::optional<QPointF> m_DraggedPosition;
    QRect m_Bounds; // where the panel may be, parent coordinates
    bool m_UserInteracted = false;
    std::optional<QPoint> m_OpeningClickPosition;

    // Title bar drag: armed on press, a drag once the pointer moves
    bool m_TitlePressed = false;
    bool m_PointerEditMode = false;
    bool m_Editing = false;
    Qt::Edges m_EditResizeEdges;
    QRect m_EditPressGeometry;
    int m_EditPressScale = 100;
    std::function<void(int, int)> m_StyleEditedCallback;
    bool m_TitleDragging = false;
    int m_TitlePressIndex = -1;  // -1 title, -2 back button
    QPoint m_TitlePressPosition; // parent coordinates
    QPoint m_TitlePressWindowPos;
    DragFinishedCallback m_DragFinishedCallback;

    // Fonts
    QFont m_LabelFont;
    QFont m_DetailFont;
    QFont m_TitleFont;
    QFont m_TabFont;
    QHash<QString, QIcon> m_MenuIcons;

    // Animations
    QPropertyAnimation* m_OpacityAnim;
    QPropertyAnimation* m_SlideAnim;    // animates x or y based on the anchor
    QVariantAnimation*  m_ContentSlideAnim; // animates content offset for level nav
    qreal  m_ContentOffset;   // horizontal paint offset during level transition
    bool   m_Closing;         // true while close animation is running
    QPoint m_TargetPosition;  // cached final position for show animation

    // Menu anchor mode and pointer position in the parent rect's coordinates.
    AnchorMode m_AnchorMode;
    std::optional<QPoint> m_TriggerPosition;
};
