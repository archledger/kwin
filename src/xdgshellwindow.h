/*
    KWin - the KDE window manager
    This file is part of the KDE project.

    SPDX-FileCopyrightText: 2015 Martin Gräßlin <mgraesslin@kde.org>
    SPDX-FileCopyrightText: 2018 David Edmundson <davidedmundson@kde.org>
    SPDX-FileCopyrightText: 2019 Vlad Zahorodnii <vlad.zahorodnii@kde.org>

    SPDX-License-Identifier: GPL-2.0-or-later
*/

#pragma once

#include "wayland/xdgshell.h"
#include "waylandwindow.h"

#include <QQueue>
#include <QTimer>

#include <optional>

namespace KDecoration3
{

class DecorationState;

}

namespace KWin
{

class AppMenuInterface;
class KillPrompt;
class PlasmaShellSurfaceInterface;
class ServerSideDecorationInterface;
class ServerSideDecorationPaletteInterface;
class XdgDialogV1Interface;
class XdgToplevelDecorationV1Interface;
class LogicalOutput;
class Tile;

struct XdgSurfaceContent
{
    double scale = 1;
    std::shared_ptr<KDecoration3::Decoration> decoration;
    std::shared_ptr<KDecoration3::DecorationState> decorationState;
    XdgToplevelInterface::States states;
};

class XdgSurfaceConfigure
{
public:
    virtual ~XdgSurfaceConfigure()
    {
    }
    virtual XdgSurfaceContent contentState() const
    {
        XdgSurfaceContent content;
        content.scale = scale;
        return content;
    }

    RectF bounds;
    Gravity gravity;
    quint32 serial;
    double scale;
    Window::GeometryRequestOrigin origin;
};

class XdgSurfaceWindow : public WaylandWindow
{
    Q_OBJECT

public:
    explicit XdgSurfaceWindow(XdgSurfaceInterface *shellSurface);
    ~XdgSurfaceWindow() override;

    WindowType windowType() const override;
    RectF frameRectToBufferRect(const RectF &rect) const override;
    void destroyWindow() override;

protected:
    void moveResizeInternal(const RectF &rect, MoveResizeMode mode) override;
    void dispatchAssignmentGeometryRequest(const RectF &rect, MoveResizeMode mode, AssignmentGeometryRequest &request) override;

    virtual XdgSurfaceConfigure *sendRoleConfigure() = 0;
    virtual void handleRoleCommit();
    virtual void handleRoleDestroyed();

    XdgSurfaceConfigure *lastAcknowledgedConfigure() const;
    KWIN_EXPORT bool hasPendingNativeGeometry() const;
    bool workspaceLayoutPendingGeneration(quint64 generation) const override;
    void scheduleConfigure();
    void sendConfigure();
    quint64 configureCommitGeneration() const;
    bool configureCommitIsCurrent(quint64 generation) const;
    std::optional<quint64> settledConfigureStamp() const override;
    bool canPlainCommitCompleteTransientRestoration() const override;
    void scheduleTransientRestoreConfigure(bool plainCommitCanComplete) override;
    std::shared_ptr<const XdgSurfaceContent> pendingContentState() const;
    // The committed frame as the requested geometry, once nothing is pending (6.8's rule) and only
    // under the Synchronize policy; false when that synchronization was refused or superseded.
    bool synchronizeCommittedGeometry(const RectF &rect, const GeometryRequestOrigin &origin, quint64 generation);
    void notifyAcceptedLayoutTransition(const GeometryRequestOrigin &origin, const RectF &previous, const RectF &accepted, quint64 previousUpdate);

    void handleConfigureAcknowledged(quint32 serial);
    void handleCommit();

    WindowType m_windowType = WindowType::Normal;

    // The gravity that's applied when the client resizes the surface on its own.
    Gravity m_spontaneousGravity = Gravity::BottomRight;

    // The gravity that's applied when the geometry changes due to a configure event.
    Gravity m_configureGravity = Gravity::BottomRight;

    XdgSurfaceInterface *m_shellSurface;
    QTimer *m_configureTimer;
    QQueue<XdgSurfaceConfigure *> m_configureEvents;
    std::unique_ptr<XdgSurfaceConfigure> m_lastAcknowledgedConfigure;
    std::optional<quint32> m_lastAcknowledgedConfigureSerial;
    // Synchronous commit dispatch identity; configure destruction may reenter this Window.
    quint64 m_configureCommitGeneration = 0;
    // The commit generation that last adopted an acknowledged configure.
    quint64 m_appliedConfigureStamp = 0;
    GeometryRequestOrigin m_lastContentOrigin;
    // Unfinished content interpretation only: no serial, bounds, gravity or tile authority.
    std::shared_ptr<const XdgSurfaceContent> m_pendingContentState;
    RectF m_windowGeometry;

    // The client size on the output's pixels that a resize to the frame size asks for, before
    // the client's own rounding: per axis, frame first where the next decoration's borders are
    // whole pixels at the scale, and client first where they are not.
    QSizeF requestedDeviceClientSize(const QSizeF &frameSize, qreal scale) const;

private:
    friend class ::TestXdgShellWindow;

    void dispatchMoveResize(const RectF &rect, MoveResizeMode mode, AssignmentGeometryRequest *guarded);
    void publishForAssignment(const RectF &rect, AssignmentGeometryRequest &request);
};

class XdgToplevelConfigure final : public XdgSurfaceConfigure
{
public:
    XdgSurfaceContent contentState() const override
    {
        XdgSurfaceContent content = XdgSurfaceConfigure::contentState();
        content.decoration = decoration;
        content.decorationState = decorationState;
        content.states = states;
        return content;
    }
    std::shared_ptr<KDecoration3::Decoration> decoration;
    std::shared_ptr<KDecoration3::DecorationState> decorationState;
    XdgToplevelInterface::States states;
    QPointer<Tile> tile = nullptr;
    quint64 transientOwnershipGeneration = 0;
};

class XdgToplevelSessionData
{
public:
    static std::optional<XdgToplevelSessionData> parse(const QVariant &variant);
    static QVariant save(const Window *window);

    std::optional<QString> outputLayoutId;
    std::optional<QPointF> position;
    std::optional<QSizeF> size;
    std::optional<bool> keepAbove;
    std::optional<bool> keepBelow;
    std::optional<bool> skipSwitcher;
    std::optional<bool> skipPager;
    std::optional<bool> skipTaskbar;
    std::optional<MaximizeMode> maximizeMode;
    std::optional<bool> fullscreen;
    std::optional<bool> minimized;
    std::optional<DecorationPolicy> decorationPolicy;
    std::optional<QStringList> desktops;
    std::optional<QStringList> activities;
    std::optional<QString> shortcut;
    std::optional<bool> excludeFromCapture;
};

class XdgToplevelWindow final : public XdgSurfaceWindow
{
    Q_OBJECT
    friend class ::TestXdgShellWindow;
    friend class TilesTest;

    enum class PingReason {
        CloseWindow,
        FocusWindow,
    };

public:
    explicit XdgToplevelWindow(XdgToplevelInterface *shellSurface);
    ~XdgToplevelWindow() override;

    XdgToplevelInterface *shellSurface() const;
    bool matchesWorkspaceLayoutFrame(const RectF &frame, const RectF &target) const;
    bool isWorkspaceLayoutRestoreTargetFeasible(const RectF &target) const;

    MaximizeMode maximizeMode() const override;
    MaximizeMode requestedMaximizeMode() const override;
    QSizeF minSize() const override;
    QSizeF maxSize() const override;
    bool isFullScreen() const override;
    bool isRequestedFullScreen() const override;
    bool isMovableAcrossScreens() const override;
    bool isMovable() const override;
    bool isResizable() const override;
    bool isCloseable() const override;
    bool isFullScreenable() const override;
    bool isMaximizable() const override;
    bool isMinimizable() const override;
    bool isPlaceable() const override;
    bool isTransient() const override;
    DecorationPolicy decorationPolicy() const override;
    void setDecorationPolicy(DecorationPolicy policy) override;
    KDecoration3::Decoration *nextDecoration() const override;
    void invalidateDecoration() override;
    QString preferredColorScheme() const override;
    bool supportsWindowRules() const override;
    void applyWindowRules() override;
    void takeFocus() override;
    bool wantsInput() const override;
    void setFullScreen(bool set) override;
    void closeWindow() override;
    void maximize(MaximizeMode mode, const RectF &restore = RectF()) override;

    void installAppMenu(AppMenuInterface *appMenu);
    void installServerDecoration(ServerSideDecorationInterface *decoration);
    void installPalette(ServerSideDecorationPaletteInterface *palette);
    void installXdgDecoration(XdgToplevelDecorationV1Interface *decoration);
    void installXdgDialogV1(XdgDialogV1Interface *dialog);
    void installPlasmaShellSurface(PlasmaShellSurfaceInterface *shellSurface);

protected:
    XdgSurfaceConfigure *sendRoleConfigure() override;
    void handleRoleCommit() override;
    void handleRoleDestroyed() override;
    void doMinimize() override;
    void doSetActive() override;
    void doSetFullScreen();
    void doSetMaximized();
    bool doStartInteractiveMoveResize() override;
    void doFinishInteractiveMoveResize() override;
    bool acceptsFocus() const override;
    void doSetQuickTileMode() override;
    void doSetSuspended() override;
    void doSetNextTargetScale() override;
    void doSetPreferredBufferTransform() override;
    void doSetPreferredColorDescription() override;
    bool canStartTransientTileRequest(const RectF &target) const override;
    bool canStartOwnedResizeRequest() const override;
    bool isTransientGeometrySettled() const override;
    bool canStartTransientRestoreRequest(const RectF &target) const override;
    bool isTransientTileTargetFeasible(const RectF &target) const override;
    RectF transientTileFrame(const RectF &tile) const override;
    bool isTransientTileFrame(const RectF &frame, const RectF &tile) const override;
    RectF transientFloatingImage(const RectF &floating) const override;
    bool canPlainCommitCompleteTransientRestoration() const override;
    bool supportsAssignmentGeometryRequest() const override;

private:
    void handleWindowTitleChanged();
    void handleAppIdChanged();
    void handleWindowMenuRequested(SeatInterface *seat, const QPointF &surfacePos, quint32 serial);
    void handleMoveRequested(SeatInterface *seat, quint32 serial);
    void handleResizeRequested(SeatInterface *seat, Gravity anchor, quint32 serial);
    void handleStatesAcknowledged(const XdgToplevelInterface::States &states);
    void handleMaximizeRequested();
    void handleUnmaximizeRequested();
    void handleFullscreenRequested(OutputInterface *output);
    void handleUnfullscreenRequested();
    void handleMinimizeRequested();
    void handleTransientForChanged();
    void handleForeignTransientForChanged(SurfaceInterface *child);
    void handlePingTimeout(quint32 serial);
    void handlePingDelayed(quint32 serial);
    void handlePongReceived(quint32 serial);
    void handleMaximumSizeChanged();
    void handleMinimumSizeChanged();
    void initialize();
    void updateMaximizeMode(MaximizeMode maximizeMode);
    void updateFullScreenMode(bool set);
    void sendPing(PingReason reason);
    std::optional<QPointF> initialPosition(const std::optional<XdgToplevelSessionData> &session) const;
    QSizeF initialSize(const std::optional<XdgToplevelSessionData> &session) const;
    bool initialKeepAbove(const std::optional<XdgToplevelSessionData> &session) const;
    bool initialKeepBelow(const std::optional<XdgToplevelSessionData> &session) const;
    bool initialSkipSwitcher(const std::optional<XdgToplevelSessionData> &session) const;
    bool initialSkipPager(const std::optional<XdgToplevelSessionData> &session) const;
    bool initialSkipTaskbar(const std::optional<XdgToplevelSessionData> &session) const;
    bool initialMinimizeMode(const std::optional<XdgToplevelSessionData> &session) const;
    DecorationPolicy initialDecorationPolicy(const std::optional<XdgToplevelSessionData> &session) const;
    MaximizeMode initialMaximizeMode(const std::optional<XdgToplevelSessionData> &session) const;
    bool initialFullScreenMode(const std::optional<XdgToplevelSessionData> &session) const;
    QVector<VirtualDesktop *> initialDesktops(const std::optional<XdgToplevelSessionData> &session) const;
    QString initialShortcut(const std::optional<XdgToplevelSessionData> &session) const;
    QStringList initialActivities(const std::optional<XdgToplevelSessionData> &session) const;
    bool initialExcludeFromCapture(const std::optional<XdgToplevelSessionData> &session) const;
    Gravity preferredConfigureGravity() const;
    Gravity preferredSpontaneousGravity() const;
    DecorationMode preferredDecorationMode() const;
    DecorationMode preferredDecorationMode(bool requestedFullScreen) const;
    void configureDecoration();
    void configureXdgDecoration(DecorationMode decorationMode);
    void configureServerDecoration(DecorationMode decorationMode);
    void clearDecoration();
    void processDecorationState(std::shared_ptr<KDecoration3::DecorationState> state);
    void updateCapabilities();
    void updateIcon();

    QPointer<AppMenuInterface> m_appMenuInterface;
    QPointer<ServerSideDecorationPaletteInterface> m_paletteInterface;
    QPointer<ServerSideDecorationInterface> m_serverDecoration;
    QPointer<XdgToplevelDecorationV1Interface> m_xdgDecoration;
    QPointer<XdgDialogV1Interface> m_xdgDialog;
    QPointer<PlasmaShellSurfaceInterface> m_plasmaShellSurface;
    XdgToplevelInterface *m_shellSurface;
    XdgToplevelInterface::States m_nextStates;
    XdgToplevelInterface::States m_acknowledgedStates;
    XdgToplevelInterface::States m_initialStates;
    XdgToplevelInterface::Capabilities m_capabilities;
    QMap<quint32, PingReason> m_pings;
    MaximizeMode m_maximizeMode = MaximizeRestore;
    MaximizeMode m_requestedMaximizeMode = MaximizeRestore;
    // Advanced by every requested-mode write so a later boundary can tell a round trip from no change.
    quint64 m_requestedMaximizeRevision = 0;
    struct OwnedMaximize
    {
        quint64 generation;
        RectF managed;
    };
    std::optional<OwnedMaximize> ownedMaximizePlan(MaximizeMode mode, MaximizeMode oldMode, const RectF &restore) const;
    bool ownedMaximizeFeasible(const RectF &managed, MaximizeMode mode, MaximizeMode oldMode) const;
    void maximizeOwned(const OwnedMaximize &plan, MaximizeMode mode, MaximizeMode oldMode, const RectF &oldGeometry, const RectF &clientArea);
    AssignmentStepResult normalizeMaximizeForAssignment(const TileAssignmentFence &before, OwnedProvenance owned = {}) override;
    bool canNormalizeMaximizeForAssignment() const override;
    // The client's limits after the rules, without the decoration's enforced minimum.
    QSizeF ruleCheckedMinimumSize() const;
    QSizeF ruleCheckedMaximumSize() const;
    void writeRequestedMaximizeMode(MaximizeMode mode);
    TransientRestoreClaim claimTransientRestoreWithMaximizeNormalization(quint64 generation) override;
    std::function<bool()> transientRestoreStateConstraint(const RectF &target, bool normalizeMaximize, bool geometryReady) const override;
    bool isMovableWithoutFullScreen() const;
    bool isResizableWithoutFullScreen() const;
    AssignmentStepResult normalizeTransientRestore(AssignmentStepResult continuation, quint64 generation, quint64 sequence) override;
    bool isTransientRestoreFrameFeasible(const RectF &target) const;
    bool isTransientClientRestoreFrameFeasible(const RectF &target) const;
    RectF transientTileFrame(const RectF &tile, bool useClientHints) const;
    // One axis of a transient tile's fit (transientTileFrame): the frame length inside the tile
    // length under the axis's borders, or none within the bounded search.
    KWIN_EXPORT static std::optional<qreal> fitLegacyTransientAxis(qreal tile, qreal leading, qreal trailing, qreal scale, qreal clientScale);
    KWIN_EXPORT static std::optional<qreal> fitClientGridTransientAxis(qreal tile, qreal leading, qreal trailing, qreal scale, qreal clientScale);
    // Advanced by every requested-fullscreen write, the state the client is told; the intent
    // revision is advanced by those writes and by every requested-output write as well, since the
    // owned geometry depends on both while the publication depends on the state alone.
    quint64 m_requestedFullScreenRevision = 0;
    quint64 m_fullScreenIntentRevision = 0;
    struct OwnedFullScreen
    {
        quint64 generation;
        RectF managed;
        // The rectangle an owned exit returns to: maximize-area extents on the maximized axes, the
        // managed extents elsewhere; exactly the managed rectangle when nothing is maximized. An
        // exit whose server decoration returns may take the owned target instead (setFullScreenOwned).
        RectF target;
        MaximizeMode maximizeMode;
        quint64 maximizeRevision;
        QPointer<LogicalOutput> requestedOutput;
        bool hadRequestedOutput;
        QSizeF minimumHint;
        QSizeF maximumHint;
    };
    std::optional<OwnedFullScreen> ownedFullScreenPlan(bool set) const;
    RectF ownedFullScreenExitGeometry(const RectF &managed, MaximizeMode maximizeMode) const;
    bool ownedFullScreenExitFeasible(const RectF &managed, MaximizeMode maximizeMode) const;
    // Legacy: the legacy path ran (selected before the first callback, or an exit it took over
    // after the shared prefix). Stopped: the owned operation ended at a boundary; nothing but the
    // state write stands. Applied: the owned geometry was requested and current at the end.
    enum class OwnedFullScreenOutcome {
        Legacy,
        Stopped,
        Applied,
    };
    OwnedFullScreenOutcome applyFullScreen(bool set);
    OwnedFullScreenOutcome setFullScreenOwned(const OwnedFullScreen &plan, bool set);
    void finishFullScreenLegacy(bool set);
    void writeRequestedFullScreen(bool set);
    void writeFullScreenRequestedOutput(LogicalOutput *output);
    QSizeF m_minimumSize = QSizeF(0, 0);
    QSizeF m_maximumSize = QSizeF(0, 0);
    DecorationPolicy m_decorationPolicy = DecorationPolicy::ClientPreference;
    bool m_isFullScreen = false;
    bool m_isRequestedFullScreen = false;
    bool m_isInitialized = false;
    bool m_isTransient = false;
    bool m_isUnrestricted = false;
    QPointer<LogicalOutput> m_fullScreenRequestedOutput;
    std::shared_ptr<KDecoration3::Decoration> m_nextDecoration;
    std::shared_ptr<KDecoration3::DecorationState> m_nextDecorationState;
    std::unique_ptr<KillPrompt> m_killPrompt;
};

class XdgPopupWindow final : public XdgSurfaceWindow
{
    Q_OBJECT

public:
    explicit XdgPopupWindow(XdgPopupInterface *shellSurface);
    ~XdgPopupWindow() override;

    bool hasPopupGrab() const override;
    void popupDone() override;
    bool isPopupWindow() const override;
    bool isTransient() const override;
    bool isPlaceable() const override;
    bool isResizable() const override;
    bool isMovable() const override;
    bool isMovableAcrossScreens() const override;
    bool isCloseable() const override;
    void closeWindow() override;
    bool wantsInput() const override;

protected:
    bool acceptsFocus() const override;
    XdgSurfaceConfigure *sendRoleConfigure() override;
    void handleRoleCommit() override;
    void handleRoleDestroyed() override;
    void doSetNextTargetScale() override;
    void doSetPreferredBufferTransform() override;
    void doSetPreferredColorDescription() override;

private:
    void handleGrabRequested(SeatInterface *seat, quint32 serial);
    void handleRepositionRequested(quint32 token);
    void initialize();
    void updateRelativePlacement();
    RectF transientPlacement() const;
    void relayout();

    XdgPopupInterface *m_shellSurface;
    RectF m_relativePlacement;
    std::optional<quint32> m_repositionToken;
    bool m_haveExplicitGrab = false;
    bool m_isInitialized = false;
};

} // namespace KWin
