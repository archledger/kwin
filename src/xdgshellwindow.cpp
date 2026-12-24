/*
    KWin - the KDE window manager
    This file is part of the KDE project.

    SPDX-FileCopyrightText: 2015 Martin Gräßlin <mgraesslin@kde.org>
    SPDX-FileCopyrightText: 2018 David Edmundson <davidedmundson@kde.org>
    SPDX-FileCopyrightText: 2019 Vlad Zahorodnii <vlad.zahorodnii@kde.org>

    SPDX-License-Identifier: GPL-2.0-or-later
*/
#include "xdgshellwindow.h"
#include "core/output.h"
#include "effect/globals.h"
#include "utils/common.h"
#if KWIN_BUILD_ACTIVITIES
#include "activities.h"
#endif
#include "core/pixelgrid.h"
#include "decorations/decorationbridge.h"
#include "input.h"
#include "killprompt.h"
#include "placement.h"
#include "tiles/tilemanager.h"
#include "tiles/transientplacementwriter.h"
#include "tiles/transienttilecontroller.h"
#include "virtualdesktops.h"
#include "wayland/appmenu.h"
#include "wayland/clientconnection.h"
#include "wayland/output.h"
#include "wayland/plasmashell.h"
#include "wayland/seat.h"
#include "wayland/server_decoration.h"
#include "wayland/server_decoration_palette.h"
#include "wayland/surface.h"
#include "wayland/tablet_v2.h"
#include "wayland/xdgdecoration_v1.h"
#include "wayland/xdgdialog_v1.h"
#include "wayland/xdgsession_v1.h"
#include "wayland_server.h"
#include "workspace.h"

#include <KDecoration3/DecoratedWindow>
#include <KDecoration3/Decoration>

#include <QPointer>
#include <QScopeGuard>

#include <cmath>
#include <limits>
#include <vector>

namespace KWin
{

static bool changeMaximizeRecursion = false;
static bool isFiniteExtent(const RectF &rect);

// Whether two logical lengths are the same number of an output's pixels. A size read back from
// a rectangle is the difference of two corners, and a frame's size is a client size plus its
// borders: wherever the output's pixel is not a binary fraction (0.8 at 125%, two thirds at
// 150%) either differs in its last bits from the number the pixel grid itself gives, and an
// exact comparison of the two refuses a frame the window has had all along. Sizes that are
// different on the grid differ by a whole pixel; the tolerance is far below that and far above
// the arithmetic's noise.
static bool samePixels(qreal left, qreal right, qreal scale)
{
    return std::isfinite(left) && std::isfinite(right) && std::isfinite(scale) && scale > 0
        && std::abs(left - right) * scale < 1.0 / 1024;
}

static bool samePixels(const QSizeF &left, const QSizeF &right, qreal scale)
{
    return samePixels(left.width(), right.width(), scale) && samePixels(left.height(), right.height(), scale);
}

// Smaller by a pixel's worth, not by the last bits of a read-back size.
static bool belowPixels(qreal length, qreal limit, qreal scale)
{
    return std::isfinite(length) && std::isfinite(limit) && std::isfinite(scale) && scale > 0
        && length < limit && !samePixels(length, limit, scale);
}

// The same rectangle on an output's pixels.
static bool samePixels(const RectF &left, const RectF &right, qreal scale)
{
    return samePixels(left.x(), right.x(), scale) && samePixels(left.y(), right.y(), scale) && samePixels(left.size(), right.size(), scale);
}

// Whether an axis's decoration borders add up to whole pixels of the output. A committed frame
// is the client on the output's pixels plus the borders. Where the borders are whole pixels,
// rounding the requested frame and then removing them gives the same client; where they are
// not (a title bar of 50 at 133% is 66.67 pixels), the two orders differ, and only rounding the
// client first asks for the frame the window commits.
static bool bordersOnPixelGrid(qreal leading, qreal trailing, qreal scale)
{
    if (!std::isfinite(leading) || !std::isfinite(trailing) || !std::isfinite(scale) || scale <= 0) {
        return false;
    }
    const qreal borders = leading + trailing;
    return samePixels(snapToPixels(borders, scale), borders, scale);
}

// The client length on the output's pixels that a frame length asks for, rounded client first.
// Same operand order as QSizeF::shrunkBy.
static qreal clientFirstDeviceLength(qreal frame, qreal leading, qreal trailing, qreal scale)
{
    return snapToPixels(frame - leading - trailing, scale);
}

XdgSurfaceWindow::XdgSurfaceWindow(XdgSurfaceInterface *shellSurface)
    : WaylandWindow(shellSurface->surface())
    , m_shellSurface(shellSurface)
    , m_configureTimer(new QTimer(this))
{
    connect(shellSurface, &XdgSurfaceInterface::configureAcknowledged,
            this, &XdgSurfaceWindow::handleConfigureAcknowledged);
    connect(shellSurface, &XdgSurfaceInterface::resetOccurred,
            this, &XdgSurfaceWindow::destroyWindow);
    connect(shellSurface->surface(), &SurfaceInterface::committed,
            this, &XdgSurfaceWindow::handleCommit);
    connect(shellSurface, &XdgSurfaceInterface::aboutToBeDestroyed,
            this, &XdgSurfaceWindow::destroyWindow);
    connect(shellSurface->surface(), &SurfaceInterface::aboutToBeDestroyed,
            this, &XdgSurfaceWindow::destroyWindow);

    // Configure events are not sent immediately, but rather scheduled to be sent when the event
    // loop is about to be idle. By doing this, we can avoid sending configure events that do
    // nothing, and implementation-wise, it's simpler.

    m_configureTimer->setSingleShot(true);
    connect(m_configureTimer, &QTimer::timeout, this, &XdgSurfaceWindow::sendConfigure);
}

XdgSurfaceWindow::~XdgSurfaceWindow()
{
}

WindowType XdgSurfaceWindow::windowType() const
{
    return m_windowType;
}

XdgSurfaceConfigure *XdgSurfaceWindow::lastAcknowledgedConfigure() const
{
    return m_lastAcknowledgedConfigure.get();
}

bool XdgSurfaceWindow::hasPendingNativeGeometry() const
{
    return m_configureTimer->isActive() || !m_configureEvents.isEmpty() || m_lastAcknowledgedConfigure
        || m_lastAcknowledgedConfigureSerial.has_value() || m_pendingContentState;
}

void XdgSurfaceWindow::scheduleConfigure()
{
    if (!isDeleted()) {
        m_configureTimer->start();
    }
}

void XdgSurfaceWindow::sendConfigure()
{
    XdgSurfaceConfigure *configureEvent = sendRoleConfigure();
    // The request that produced this configure's geometry, recorded before any callback runs.
    configureEvent->origin = m_geometryRequestOrigin;
    m_configureEvents.append(configureEvent);
}

bool XdgSurfaceWindow::workspaceLayoutPendingGeneration(quint64 generation) const
{
    if (m_configureTimer->isActive() && m_geometryRequestOrigin.geometryGeneration == generation) {
        return true;
    }
    for (const auto *event : std::as_const(m_configureEvents)) {
        if (event->origin.geometryGeneration == generation) {
            return true;
        }
    }
    return (m_lastAcknowledgedConfigure && m_lastAcknowledgedConfigure->origin.geometryGeneration == generation)
        || (m_pendingContentState && m_lastContentOrigin.geometryGeneration == generation);
}

void XdgSurfaceWindow::handleConfigureAcknowledged(quint32 serial)
{
    m_lastAcknowledgedConfigureSerial = serial;
}

void XdgSurfaceWindow::handleCommit()
{
    if (isDeleted()) {
        return;
    }
    ref();
    const auto lifetime = qScopeGuard([this]() {
        unref();
    });
    if (!m_shellSurface->isConfigured()) {
        return;
    }

    if (!surface()->buffer()) {
        return;
    }

    const auto exhausted = std::numeric_limits<quint64>::max();
    if (m_configureCommitGeneration >= exhausted - 1) {
        m_configureCommitGeneration = exhausted;
        return;
    }
    const auto generation = ++m_configureCommitGeneration;
    const auto current = [&]() {
        return !isDeleted() && m_configureCommitGeneration == generation;
    };
    // Consume this invocation's ACK before any destructor can invoke a nested commit.
    const auto acknowledgedSerial = std::exchange(m_lastAcknowledgedConfigureSerial, std::nullopt);
    std::vector<std::unique_ptr<XdgSurfaceConfigure>> retired;
    std::shared_ptr<const XdgSurfaceContent> retiredContent;
    retired.push_back(std::move(m_lastAcknowledgedConfigure));
    if (acknowledgedSerial.has_value()) {
        const quint32 serial = acknowledgedSerial.value();
        // Serials are wrapping identifiers, not an ordering relation. Find the unique
        // event first, then consume its chronological prefix without touching successors.
        qsizetype matchedIndex = -1;
        for (qsizetype i = 0; i < m_configureEvents.size(); ++i) {
            if (m_configureEvents[i]->serial == serial) {
                if (matchedIndex != -1) {
                    matchedIndex = -1;
                    break;
                }
                matchedIndex = i;
            }
        }
        for (qsizetype i = 0; i <= matchedIndex; ++i) {
            std::unique_ptr<XdgSurfaceConfigure> event(m_configureEvents.takeFirst());
            if (i == matchedIndex) {
                m_lastAcknowledgedConfigure = std::move(event);
                m_appliedConfigureStamp = generation;
            } else {
                retired.push_back(std::move(event));
            }
        }
        if (m_lastAcknowledgedConfigure) {
            m_lastContentOrigin = m_lastAcknowledgedConfigure->origin;
            retiredContent = std::exchange(m_pendingContentState, std::make_shared<const XdgSurfaceContent>(m_lastAcknowledgedConfigure->contentState()));
        } else if (m_lastContentOrigin.kind != GeometryRequestOrigin::Kind::StackPlacement
                   && !m_lastContentOrigin.hasLayoutProvider()) {
            m_lastContentOrigin = GeometryRequestOrigin{};
        }
    }
    // Detach the complete prefix first. Releasing an obsolete decoration can close the
    // Window or dispatch another commit, either of which may replace the remaining queue.
    const auto dispose = [&]() {
        for (auto &event : retired) {
            event.reset();
        }
        retired.clear();
    };
    dispose();
    retiredContent.reset();
    if (!current()) {
        return;
    }

    // The content interpretation (acknowledged now, or carried into this commit unfinished).
    if (const auto content = pendingContentState()) {
        setTargetScale(content->scale);
        if (!current()) {
            return;
        }
    }

    const bool acknowledged = lastAcknowledgedConfigure() != nullptr;
    const auto acknowledgedOrigin = m_lastContentOrigin;
    handleRoleCommit();
    if (!current()) {
        return;
    }
    // The acknowledged configure of the live restoration, now committed, is the native
    // completion boundary; every other origin is a no-op inside (an unacknowledged commit, a
    // superseded configure's late acknowledgement, a cancelled attempt). A nested plain commit
    // that runs before placement has landed on moveResizeGeometry() must not complete early.
    const bool restorationLanded = acknowledged || frameGeometry() == moveResizeGeometry();
    completeTransientRestoration(restorationLanded ? m_lastContentOrigin : GeometryRequestOrigin{});
    auto completedContent = std::move(m_pendingContentState);
    retired.push_back(std::move(m_lastAcknowledgedConfigure));
    dispose();
    completedContent.reset();
    if (!current()) {
        return;
    }

    observeWorkspaceLayoutCommit(QRectF(frameGeometry()), acknowledged, surface()->commitHasBufferAttachment(), acknowledgedOrigin);
    if (!current()) {
        return;
    }

    QPointer<XdgSurfaceWindow> guard(this);
    markAsMapped();
    if (guard && current()) {
        guard->notifyRequestedGeometryChanged();
    }
}

void XdgSurfaceWindow::handleRoleCommit()
{
}

quint64 XdgSurfaceWindow::configureCommitGeneration() const
{
    return m_configureCommitGeneration;
}

bool XdgSurfaceWindow::configureCommitIsCurrent(quint64 generation) const
{
    return !isDeleted() && generation == m_configureCommitGeneration;
}

std::optional<quint64> XdgSurfaceWindow::settledConfigureStamp() const
{
    // Until its commit finishes, an applied configure's content is unsettled, also when a nested
    // commit carries it.
    if (m_pendingContentState) {
        return std::nullopt;
    }
    return m_appliedConfigureStamp;
}

bool XdgSurfaceWindow::canPlainCommitCompleteTransientRestoration() const
{
    const QSizeF committedFrameSize = frameGeometry().size();
    const qreal scale = std::max(targetScale(), nextTargetScale());
    for (const XdgSurfaceConfigure *configureEvent : std::as_const(m_configureEvents)) {
        if (configureEvent->origin == m_geometryRequestOrigin) {
            continue;
        }
        if (scale > 0 ? !samePixels(configureEvent->bounds.size(), committedFrameSize, scale)
                      : configureEvent->bounds.size() != committedFrameSize) {
            return false;
        }
        if (configureEvent->scale != targetScale()) {
            return false;
        }
    }
    return true;
}

void XdgSurfaceWindow::scheduleTransientRestoreConfigure(bool plainCommitCanComplete)
{
    // The tile release's state configure is normally still scheduled and will carry the current
    // origin. If it already left (an event loop ran during the claim or the dispatch), the
    // restoration needs its own when the client may still answer an outstanding older configure,
    // or when a plain commit can no longer complete it.
    if (m_configureTimer->isActive() || (plainCommitCanComplete && m_configureEvents.isEmpty())) {
        return;
    }
    for (const XdgSurfaceConfigure *event : std::as_const(m_configureEvents)) {
        if (event->origin == m_geometryRequestOrigin) {
            return;
        }
    }
    scheduleConfigure();
}

std::shared_ptr<const XdgSurfaceContent> XdgSurfaceWindow::pendingContentState() const
{
    return m_pendingContentState;
}

bool XdgSurfaceWindow::synchronizeCommittedGeometry(const RectF &rect, const GeometryRequestOrigin &origin, quint64 generation)
{
    // While a configure is scheduled or unacknowledged the committed frame is not the requested
    // geometry: synchronizing would roll it back to an older configure's state.
    if (m_configureTimer->isActive() || !m_configureEvents.isEmpty()) {
        return true;
    }
    if (configurePlacementPolicy(origin) != ConfigurePlacementPolicy::Synchronize) {
        return true;
    }
    const auto result = synchronizeConfigureGeometry(rect, origin, [this, generation]() {
        return configureCommitIsCurrent(generation);
    });
    return result.outcome == AssignmentStepOutcome::AppliedCurrent;
}

void XdgSurfaceWindow::moveResizeInternal(const RectF &rect, MoveResizeMode mode)
{
    dispatchMoveResize(rect, mode, nullptr);
}

void XdgSurfaceWindow::dispatchAssignmentGeometryRequest(const RectF &rect, MoveResizeMode mode, AssignmentGeometryRequest &request)
{
    dispatchMoveResize(rect, mode, &request);
}

QSizeF XdgSurfaceWindow::requestedDeviceClientSize(const QSizeF &frameSize, qreal scale) const
{
    QSizeF client = nextFrameSizeToClientSize(snapToPixels(frameSize, scale));
    if (const auto decoration = nextDecoration()) {
        const QMarginsF borders = decoration->nextState()->borders();
        if (!bordersOnPixelGrid(borders.left(), borders.right(), scale)) {
            client.setWidth(clientFirstDeviceLength(frameSize.width(), borders.left(), borders.right(), scale));
        }
        if (!bordersOnPixelGrid(borders.top(), borders.bottom(), scale)) {
            client.setHeight(clientFirstDeviceLength(frameSize.height(), borders.top(), borders.bottom(), scale));
        }
    }
    return client;
}

void XdgSurfaceWindow::dispatchMoveResize(const RectF &rect, MoveResizeMode mode, AssignmentGeometryRequest *guarded)
{
    const auto generation = geometryRequestGeneration();
    const auto origin = m_geometryRequestOrigin;
    const auto current = [&]() {
        if (!geometryRequestIsCurrent(generation) || !transientGeometryRequestIsCurrent(generation)) {
            return false;
        }
        return !guarded || assignmentResultIsCurrent(guarded->result);
    };
    const auto refreshStackContentOrigin = [this]() {
        const auto origin = m_configureEvents.isEmpty() ? m_lastContentOrigin : m_configureEvents.constLast()->origin;
        if ((origin.kind == GeometryRequestOrigin::Kind::StackPlacement || origin.hasLayoutProvider())
            && origin != m_geometryRequestOrigin) {
            // Without a new configure the client would keep committing in the old stack
            // lineage, even on a later spontaneous resize. Let it adopt the new request.
            scheduleConfigure();
        }
    };
    Q_EMIT frameGeometryAboutToChange();
    if (!current()) {
        if (guarded) {
            guarded->result.checkpoint.reset();
        }
        return;
    }

    if (mode != MoveResizeMode::Move) {
        // xdg-shell doesn't support fractional sizes, so the requested
        // and current client sizes have to be rounded to integers. The requested client is
        // rounded per axis as sendRoleConfigure rounds it: frame first where the borders are
        // whole pixels, client first where they are not.
        const QSizeF roundedRequestedClientSize = surface()->snappedSize(requestedDeviceClientSize(rect.size(), nextTargetScale()));

        const QSizeF roundedCommittedClientSize = surface()->snappedSize(clientSize());
        geometryResizeSubmitted(generation);

        const auto anyResizeSinceCommit = [this]() -> bool {
            const QSizeF committedFrameSize = frameGeometry().size();
            const qreal scale = std::max(targetScale(), nextTargetScale());
            for (const XdgSurfaceConfigure *configureEvent : std::as_const(m_configureEvents)) {
                if (scale > 0 ? !samePixels(configureEvent->bounds.size(), committedFrameSize, scale)
                              : configureEvent->bounds.size() != committedFrameSize) {
                    return true;
                }
            }
            return false;
        };

        const bool decorationMatches = decoration() == nextDecoration()
            && clientSizeToFrameSize(roundedCommittedClientSize) == nextClientSizeToFrameSize(roundedCommittedClientSize);
        const bool resizePending = anyResizeSinceCommit();
        if (decorationMatches && roundedRequestedClientSize == roundedCommittedClientSize && (guarded || !resizePending)) {
            const RectF snappedRect = RectF(rect.topLeft(), nextClientSizeToFrameSize(snapToPixels(roundedCommittedClientSize, nextTargetScale())));
            const RectF target = m_configureGravity.apply(snappedRect, rect);
            const RectF previousFrame = m_frameGeometry;
            const auto previousUpdate = m_geometryUpdateGeneration;
            if (guarded) {
                if (resizePending) {
                    scheduleConfigure();
                } else {
                    refreshStackContentOrigin();
                }
                publishForAssignment(target, *guarded);
            } else {
                // The request is resolved here, with no configure and nothing for the client to
                // commit: what is published is the request's image on the output's pixels, and
                // the requested geometry follows it through the synchronization a configure's
                // commit uses (synchronizeCommittedGeometry). Left at the rectangle that was
                // asked for, it would differ from the frame until the client's next commit, and
                // the window would read as unsettled for that long. Where half a pixel carries
                // the image's center to another output, the synchronization takes the output
                // and its properties with it, as it does for a committed frame. A guarded
                // request keeps its rectangle on purpose: its caller compares the requested
                // geometry with the rectangle it asked for (a tile's, a restoration's).
                if (target != rect) {
                    const auto requestIsCurrent = [this, generation]() {
                        return geometryRequestIsCurrent(generation) && transientGeometryRequestIsCurrent(generation);
                    };
                    // A refused synchronization leaves the request as it was asked; a newer
                    // request from one of its callbacks ends this one.
                    if (synchronizeConfigureGeometry(target, m_geometryRequestOrigin, requestIsCurrent).outcome != AssignmentStepOutcome::AppliedCurrent
                        && !current()) {
                        return;
                    }
                }
                refreshStackContentOrigin();
                updateGeometry(target);
            }
            if (current()) {
                notifyAcceptedLayoutTransition(origin, previousFrame, target, previousUpdate);
            }
        } else {
            scheduleConfigure();
            if (guarded) {
                // Staged for the coalesced configure, neither sent nor completed. Staging runs no
                // callbacks, so the checkpoint taken before it is validated, not replaced.
                guarded->dispatch = AssignmentRequestDispatch::Queued;
                if (current()) {
                    guarded->result.outcome = AssignmentStepOutcome::AppliedCurrent;
                } else {
                    guarded->result.checkpoint.reset();
                }
            }
        }
    } else {
        // If the window is moved, cancel any queued window position updates.
        for (XdgSurfaceConfigure *configureEvent : std::as_const(m_configureEvents)) {
            configureEvent->bounds.moveTopLeft(rect.topLeft());
            configureEvent->gravity = Gravity::BottomRight;
        }
        const RectF target(rect.topLeft(), size());
        refreshStackContentOrigin();
        if (guarded) {
            publishForAssignment(target, *guarded);
        } else {
            updateGeometry(target);
        }
    }
}

void XdgSurfaceWindow::publishForAssignment(const RectF &rect, AssignmentGeometryRequest &request)
{
    // Fences do not observe the publication generation, so a nested drain during earlier callbacks
    // can have consumed the headroom reserved at preflight. Detect that here rather than letting
    // the publication helper refuse after this request has already mutated state.
    if (m_geometryUpdateGeneration >= std::numeric_limits<quint64>::max() - 1) {
        request.result.checkpoint.reset();
        return;
    }
    request.dispatch = AssignmentRequestDispatch::Published;
    updateGeometryInternal(rect, &request.result);
}

void XdgSurfaceWindow::notifyAcceptedLayoutTransition(const GeometryRequestOrigin &origin, const RectF &previous, const RectF &accepted, quint64 previousUpdate)
{
    if (!origin.layoutTransition || previous == accepted || m_geometryUpdateGeneration != previousUpdate + 1
        || !geometryRequestIsCurrent(origin.geometryGeneration) || m_geometryRequestOrigin != origin
        || m_frameGeometry != accepted || !readyForPainting() || isInteractiveMoveResize()
        || isFullScreen() || isRequestedFullScreen()
        || requestedMaximizeMode() != MaximizeRestore || maximizeMode() != MaximizeRestore) {
        return;
    }
    switch (origin.kind) {
    case GeometryRequestOrigin::Kind::StackPlacement: {
        const auto controller = workspace()->transientTileController();
        if (!controller || !controller->layoutTransitionTreeIsCurrent(origin.layoutTreeGeneration())) {
            return;
        }
        break;
    }
    case GeometryRequestOrigin::Kind::WorkspaceLayout:
    case GeometryRequestOrigin::Kind::LayoutStackRestore: {
        const auto writer = workspace()->placementWriter();
        if (!writer || !writer->isProviderRegistered(origin.authority.provider)) {
            return;
        }
        break;
    }
    case GeometryRequestOrigin::Kind::Restoration:
        if (!transientRestoreRequestIsCurrent(origin.authority.ownership.generation, origin.authority.ownership.restoreSequence)
            || !transientProviderIsCurrent(*m_transientOwnership)) {
            return;
        }
        break;
    case GeometryRequestOrigin::Kind::OwnedGeometry:
        if (!transientOwnershipIsCurrent(origin.authority.ownership.generation)
            && !transientAdoptionRequestIsCurrent(origin.authority.ownership.generation, origin.geometryGeneration)) {
            return;
        }
        break;
    case GeometryRequestOrigin::Kind::Unclassified:
    case GeometryRequestOrigin::Kind::Ordinary:
        return;
    }
    Q_EMIT layoutTransitionRequested(previous, accepted);
}

RectF XdgSurfaceWindow::frameRectToBufferRect(const RectF &rect) const
{
    const qreal left = rect.left() + borderLeft() - m_windowGeometry.left();
    const qreal top = rect.top() + borderTop() - m_windowGeometry.top();
    return RectF(QPointF(left, top), snapToPixels(surface()->size(), m_targetScale));
}

void XdgSurfaceWindow::handleRoleDestroyed()
{
    m_shellSurface->disconnect(this);
    m_shellSurface->surface()->disconnect(this);
}

void XdgSurfaceWindow::destroyWindow()
{
    handleRoleDestroyed();
    markAsDeleted();
    Q_EMIT closed();

    stopDelayedInteractiveMoveResize();
    if (isInteractiveMoveResize()) {
        leaveInteractiveMoveResize();
        Q_EMIT interactiveMoveResizeFinished();
    }
    m_configureTimer->stop();
    qDeleteAll(m_configureEvents);
    m_configureEvents.clear();
    StackingUpdatesBlocker blocker(workspace());
    workspace()->rulebook()->discardUsed(this, true);
    waylandServer()->removeWindow(this);
    cleanGrouping();

    unref();
}

std::optional<XdgToplevelSessionData> XdgToplevelSessionData::parse(const QVariant &variant)
{
    if (variant.isNull()) {
        return std::nullopt;
    }

    XdgToplevelSessionData data;

    const QVariantHash vardict = variant.toHash();
    for (const auto &[key, value] : vardict.asKeyValueRange()) {
        if (key == QStringLiteral("position")) {
            data.position = value.toPointF();
        } else if (key == QStringLiteral("outputLayoutId")) {
            data.outputLayoutId = value.toString();
        } else if (key == QStringLiteral("size")) {
            data.size = value.toSizeF();
        } else if (key == QStringLiteral("keepAbove")) {
            data.keepAbove = value.toBool();
        } else if (key == QStringLiteral("keepBelow")) {
            data.keepBelow = value.toBool();
        } else if (key == QStringLiteral("skipSwitcher")) {
            data.skipSwitcher = value.toBool();
        } else if (key == QStringLiteral("skipPager")) {
            data.skipPager = value.toBool();
        } else if (key == QStringLiteral("skipTaskbar")) {
            data.skipTaskbar = value.toBool();
        } else if (key == QStringLiteral("maximizeMode")) {
            data.maximizeMode = MaximizeMode(value.toUInt());
        } else if (key == QStringLiteral("fullscreenMode")) {
            data.fullscreen = value.toBool();
        } else if (key == QStringLiteral("minimizeMode")) {
            data.minimized = value.toBool();
        } else if (key == QStringLiteral("desktops")) {
            data.desktops = value.toStringList();
        } else if (key == QStringLiteral("activities")) {
            data.activities = value.toStringList();
        } else if (key == QStringLiteral("decorationPolicy")) {
            data.decorationPolicy = DecorationPolicy(value.toUInt());
        } else if (key == QStringLiteral("shortcut")) {
            data.shortcut = value.toString();
        } else if (key == QStringLiteral("excludeFromCapture")) {
            data.excludeFromCapture = value.toBool();
        }
    }

    return data;
}

QVariant XdgToplevelSessionData::save(const Window *window)
{
    return QVariantHash{
        {QStringLiteral("position"), window->moveResizeGeometry().topLeft()},
        {QStringLiteral("outputLayoutId"), workspace()->outputLayoutId()},
        {QStringLiteral("size"), window->moveResizeGeometry().size()},
        {QStringLiteral("keepAbove"), window->keepAbove()},
        {QStringLiteral("keepBelow"), window->keepBelow()},
        {QStringLiteral("skipSwitcher"), window->skipSwitcher()},
        {QStringLiteral("skipPager"), window->skipPager()},
        {QStringLiteral("skipTaskbar"), window->skipTaskbar()},
        {QStringLiteral("maximizeMode"), uint(window->requestedMaximizeMode())},
        {QStringLiteral("fullscreenMode"), window->isRequestedFullScreen()},
        {QStringLiteral("minimizeMode"), window->isMinimized()},
        {QStringLiteral("desktops"), window->desktopIds()},
        {QStringLiteral("activities"), window->activities()},
        {QStringLiteral("decorationPolicy"), uint(window->decorationPolicy())},
        {QStringLiteral("shortcut"), window->shortcut().toString()},
        {QStringLiteral("excludeFromCapture"), window->excludeFromCapture()},
    };
}

XdgToplevelWindow::XdgToplevelWindow(XdgToplevelInterface *shellSurface)
    : XdgSurfaceWindow(shellSurface->xdgSurface())
    , m_shellSurface(shellSurface)
{
    setOutput(workspace()->activeOutput());
    setMoveResizeOutput(workspace()->activeOutput());
    setDesktops({VirtualDesktopManager::self()->currentDesktop()});
#if KWIN_BUILD_ACTIVITIES
    if (auto a = Workspace::self()->activities()) {
        setOnActivities({a->current()});
    }
#endif
    move(workspace()->activeOutput()->geometry().center());

    m_spontaneousGravity = preferredSpontaneousGravity();
    m_configureGravity = preferredConfigureGravity();

    connect(shellSurface, &XdgToplevelInterface::titleChanged,
            this, &XdgToplevelWindow::handleWindowTitleChanged);
    connect(shellSurface, &XdgToplevelInterface::appIdChanged,
            this, &XdgToplevelWindow::handleAppIdChanged);
    connect(shellSurface, &XdgToplevelInterface::windowMenuRequested,
            this, &XdgToplevelWindow::handleWindowMenuRequested);
    connect(shellSurface, &XdgToplevelInterface::moveRequested,
            this, &XdgToplevelWindow::handleMoveRequested);
    connect(shellSurface, &XdgToplevelInterface::resizeRequested,
            this, &XdgToplevelWindow::handleResizeRequested);
    connect(shellSurface, &XdgToplevelInterface::maximizeRequested,
            this, &XdgToplevelWindow::handleMaximizeRequested);
    connect(shellSurface, &XdgToplevelInterface::unmaximizeRequested,
            this, &XdgToplevelWindow::handleUnmaximizeRequested);
    connect(shellSurface, &XdgToplevelInterface::fullscreenRequested,
            this, &XdgToplevelWindow::handleFullscreenRequested);
    connect(shellSurface, &XdgToplevelInterface::unfullscreenRequested,
            this, &XdgToplevelWindow::handleUnfullscreenRequested);
    connect(shellSurface, &XdgToplevelInterface::minimizeRequested,
            this, &XdgToplevelWindow::handleMinimizeRequested);
    connect(shellSurface, &XdgToplevelInterface::parentXdgToplevelChanged,
            this, &XdgToplevelWindow::handleTransientForChanged);
    connect(shellSurface, &XdgToplevelInterface::initializeRequested,
            this, &XdgToplevelWindow::initialize);
    connect(shellSurface, &XdgToplevelInterface::aboutToBeDestroyed,
            this, &XdgToplevelWindow::destroyWindow);
    connect(shellSurface, &XdgToplevelInterface::maximumSizeChanged,
            this, &XdgToplevelWindow::handleMaximumSizeChanged);
    connect(shellSurface, &XdgToplevelInterface::minimumSizeChanged,
            this, &XdgToplevelWindow::handleMinimumSizeChanged);
    connect(shellSurface->shell(), &XdgShellInterface::pingTimeout,
            this, &XdgToplevelWindow::handlePingTimeout);
    connect(shellSurface->shell(), &XdgShellInterface::pingDelayed,
            this, &XdgToplevelWindow::handlePingDelayed);
    connect(shellSurface->shell(), &XdgShellInterface::pongReceived,
            this, &XdgToplevelWindow::handlePongReceived);

    connect(waylandServer(), &WaylandServer::foreignTransientChanged,
            this, &XdgToplevelWindow::handleForeignTransientForChanged);

    connect(shellSurface, &XdgToplevelInterface::customIconChanged, this, &XdgToplevelWindow::updateIcon);
    connect(this, &XdgToplevelWindow::desktopFileNameChanged, this, &XdgToplevelWindow::updateIcon);

    connect(shellSurface, &XdgToplevelInterface::tagChanged, this, [this]() {
        if (m_tag == m_shellSurface->tag()) {
            return;
        }
        m_tag = m_shellSurface->tag();
        Q_EMIT tagChanged();
        if (m_isInitialized) {
            evaluateWindowRules();
        }
    });
    connect(shellSurface, &XdgToplevelInterface::descriptionChanged, this, [this]() {
        setDescription(m_shellSurface->description());
    });
}

XdgToplevelWindow::~XdgToplevelWindow()
{
    if (m_killPrompt) {
        m_killPrompt->quit();
    }
}

void XdgToplevelWindow::handleRoleDestroyed()
{
    if (XdgToplevelSessionV1Interface *session = m_shellSurface->session()) {
        session->write(XdgToplevelSessionData::save(this));
    }

    destroyWindowManagementInterface();

    if (m_appMenuInterface) {
        m_appMenuInterface->disconnect(this);
    }
    if (m_paletteInterface) {
        m_paletteInterface->disconnect(this);
    }
    if (m_xdgDecoration) {
        m_xdgDecoration->disconnect(this);
    }
    if (m_serverDecoration) {
        m_serverDecoration->disconnect(this);
    }
    if (m_xdgDialog) {
        m_xdgDialog->disconnect(this);
    }
    if (m_plasmaShellSurface) {
        m_plasmaShellSurface->disconnect(this);
    }

    m_shellSurface->disconnect(this);

    disconnect(waylandServer(), &WaylandServer::foreignTransientChanged,
               this, &XdgToplevelWindow::handleForeignTransientForChanged);

    XdgSurfaceWindow::handleRoleDestroyed();
}

XdgToplevelInterface *XdgToplevelWindow::shellSurface() const
{
    return m_shellSurface;
}

MaximizeMode XdgToplevelWindow::maximizeMode() const
{
    return m_maximizeMode;
}

MaximizeMode XdgToplevelWindow::requestedMaximizeMode() const
{
    return m_requestedMaximizeMode;
}

QSizeF XdgToplevelWindow::ruleCheckedMinimumSize() const
{
    return rules()->checkMinSize(m_minimumSize);
}

QSizeF XdgToplevelWindow::ruleCheckedMaximumSize() const
{
    return rules()->checkMaxSize(QSizeF(m_maximumSize.width() > 0 ? m_maximumSize.width() : INT_MAX,
                                        m_maximumSize.height() > 0 ? m_maximumSize.height() : INT_MAX));
}

QSizeF XdgToplevelWindow::minSize() const
{
    const int enforcedMinimum = m_nextDecoration ? 150 : 20;
    return ruleCheckedMinimumSize().expandedTo(QSizeF(enforcedMinimum, enforcedMinimum));
}

QSizeF XdgToplevelWindow::maxSize() const
{
    return ruleCheckedMaximumSize().expandedTo(minSize());
}

bool XdgToplevelWindow::isFullScreen() const
{
    return m_isFullScreen;
}

bool XdgToplevelWindow::isRequestedFullScreen() const
{
    return m_isRequestedFullScreen;
}

bool XdgToplevelWindow::isMovable() const
{
    return !isRequestedFullScreen() && isMovableWithoutFullScreen();
}

bool XdgToplevelWindow::isMovableWithoutFullScreen() const
{
    // The tail of isMovable() without the requested-fullscreen refusal: a restore attempt that
    // normalizes fullscreen out judges movability for the state after its mode write.
    if (isSpecialWindow() && !isSplash() && !isToolbar()) {
        return false;
    }
    if (rules()->checkPosition(invalidPoint) != invalidPoint) {
        return false;
    }
    if (!options->interactiveWindowMoveEnabled()) {
        return false;
    }
    return true;
}

bool XdgToplevelWindow::isMovableAcrossScreens() const
{
    if (isSpecialWindow() && !isSplash() && !isToolbar()) {
        return false;
    }
    if (rules()->checkPosition(invalidPoint) != invalidPoint) {
        return false;
    }
    if (!options->interactiveWindowMoveEnabled()) {
        return false;
    }
    return true;
}

bool XdgToplevelWindow::isResizable() const
{
    return !isRequestedFullScreen() && isResizableWithoutFullScreen();
}

bool XdgToplevelWindow::isResizableWithoutFullScreen() const
{
    // The tail of isResizable() without the requested-fullscreen refusal; see
    // isMovableWithoutFullScreen().
    if (isSpecialWindow() && !isAppletPopup()) {
        return false;
    }
    if (rules()->checkSize(QSize()).isValid()) {
        return false;
    }
    const QSizeF min = minSize();
    const QSizeF max = maxSize();
    return min.width() < max.width() || min.height() < max.height();
}

bool XdgToplevelWindow::isCloseable() const
{
    return rules()->checkCloseable(!isDesktop() && !isDock());
}

bool XdgToplevelWindow::isFullScreenable() const
{
    if (!rules()->checkFullScreen(true)) {
        return false;
    }
    return !isSpecialWindow();
}

bool XdgToplevelWindow::isMaximizable() const
{
    if (!isResizable() || isAppletPopup()) {
        return false;
    }
    if (rules()->checkMaximize(MaximizeRestore) != MaximizeRestore || rules()->checkMaximize(MaximizeFull) != MaximizeFull) {
        return false;
    }
    return true;
}

bool XdgToplevelWindow::isMinimizable() const
{
    if ((isSpecialWindow() && !isTransient()) || isAppletPopup()) {
        return false;
    }
    if (!rules()->checkMinimize(true)) {
        return false;
    }
    return true;
}

bool XdgToplevelWindow::isPlaceable() const
{
    if (m_plasmaShellSurface) {
        return !m_plasmaShellSurface->isPositionSet() && !m_plasmaShellSurface->wantsOpenUnderCursor();
    }
    return true;
}

bool XdgToplevelWindow::isTransient() const
{
    return m_isTransient;
}

DecorationPolicy XdgToplevelWindow::decorationPolicy() const
{
    return m_decorationPolicy;
}

void XdgToplevelWindow::setDecorationPolicy(DecorationPolicy policy)
{
    const auto effectivePolicy = rules()->checkDecorationPolicy(policy);
    if (m_decorationPolicy == effectivePolicy) {
        return;
    }
    m_decorationPolicy = effectivePolicy;
    configureDecoration();
    updateWindowRules(Rules::DecorationPolicy);
    Q_EMIT decorationPolicyChanged();
}

KDecoration3::Decoration *XdgToplevelWindow::nextDecoration() const
{
    return m_nextDecoration.get();
}

void XdgToplevelWindow::invalidateDecoration()
{
    clearDecoration();
    configureDecoration();
}

bool XdgToplevelWindow::supportsWindowRules() const
{
    return true;
}

void XdgToplevelWindow::applyWindowRules()
{
    WaylandWindow::applyWindowRules();
    updateCapabilities();
}

void XdgToplevelWindow::closeWindow()
{
    if (isDeleted()) {
        return;
    }
    if (isCloseable()) {
        sendPing(PingReason::CloseWindow);
        m_shellSurface->sendClose();
    }
}

XdgSurfaceConfigure *XdgToplevelWindow::sendRoleConfigure()
{
    surface()->setPreferredBufferScale(nextTargetScale());
    surface()->setPreferredBufferTransform(preferredBufferTransform());
    surface()->setPreferredColorDescription(preferredColorDescription());

    QSizeF framePadding(0, 0);
    QMarginsF borders;
    if (m_nextDecoration) {
        borders = m_nextDecorationState->borders();
        framePadding.setWidth(borders.left() + borders.right());
        framePadding.setHeight(borders.top() + borders.bottom());
    }

    const qreal scale = nextTargetScale();
    QSizeF nextClientSize = snapToPixels(moveResizeGeometry().size(), scale);
    if (!nextClientSize.isEmpty()) {
        // The same per-axis rule as dispatchMoveResize: frame first where the borders are whole
        // pixels, client first where they are not.
        const qreal width = bordersOnPixelGrid(borders.left(), borders.right(), scale)
            ? nextClientSize.width() - framePadding.width()
            : clientFirstDeviceLength(moveResizeGeometry().width(), borders.left(), borders.right(), scale);
        const qreal height = bordersOnPixelGrid(borders.top(), borders.bottom(), scale)
            ? nextClientSize.height() - framePadding.height()
            : clientFirstDeviceLength(moveResizeGeometry().height(), borders.top(), borders.bottom(), scale);
        nextClientSize.setWidth(std::max(1.0, width));
        nextClientSize.setHeight(std::max(1.0, height));
    }

    if (nextClientSize.isEmpty()) {
        QSizeF bounds = workspace()->clientArea(PlacementArea, this, moveResizeOutput()).size();
        bounds.setWidth(std::max(1.0, bounds.width() - framePadding.width()));
        bounds.setHeight(std::max(1.0, bounds.height() - framePadding.height()));
        m_shellSurface->sendConfigureBounds(bounds);
    }

    const quint32 serial = m_shellSurface->sendConfigure(nextClientSize, m_nextStates);

    XdgToplevelConfigure *configureEvent = new XdgToplevelConfigure();
    configureEvent->bounds = moveResizeGeometry();
    configureEvent->states = m_nextStates;
    configureEvent->decoration = m_nextDecoration;
    configureEvent->decorationState = m_nextDecorationState;
    configureEvent->serial = serial;
    configureEvent->tile = m_requestedTile;
    configureEvent->transientOwnershipGeneration = requestedTransientTileGeneration();
    configureEvent->gravity = m_configureGravity;
    configureEvent->scale = m_nextTargetScale;

    if (!isInteractiveMoveResize()) {
        m_configureGravity = preferredConfigureGravity();
    }

    return configureEvent;
}

void XdgToplevelWindow::handleRoleCommit()
{
    // The content is the acknowledged configure's interpretation, or the one carried into this
    // commit unfinished; the placement authority is the content origin's policy, evaluated at each
    // use (callbacks between the steps can change it), and only an acknowledged configure places.
    const auto generation = configureCommitGeneration();
    const auto origin = m_lastContentOrigin;
    const auto content = pendingContentState();
    if (content) {
        const auto nextDecoration = content->decoration;
        const auto nextState = content->decorationState;
        if (nextDecoration) {
            nextDecoration->apply(nextState);
            if (!configureCommitIsCurrent(generation)) {
                return;
            }
        }

        if (decoration() != nextDecoration.get()) {
            setDecoration(nextDecoration);
            if (!configureCommitIsCurrent(generation)) {
                return;
            }
            updateShadow();
        }
    }

    const auto oldWindowGeometry = m_windowGeometry;
    m_windowGeometry = snapToPixels(m_shellSurface->xdgSurface()->windowGeometry(), targetScale());

    bool fullscreen = isFullScreen();
    if (content) {
        fullscreen = content->states & XdgToplevelInterface::State::FullScreen;
    }

    const XdgSurfaceConfigure *acknowledgedConfigure = lastAcknowledgedConfigure();
    // An obsolete restoration's configure (ContentOnly) contributes its content, never its position.
    const XdgSurfaceConfigure *placement = configurePlacementPolicy(origin) != ConfigurePlacementPolicy::ContentOnly ? acknowledgedConfigure : nullptr;
    const auto workspaceTarget = [&]() -> std::optional<RectF> {
        if (acknowledgedConfigure || origin.kind != GeometryRequestOrigin::Kind::WorkspaceLayout
            || configurePlacementPolicy(origin) == ConfigurePlacementPolicy::ContentOnly) {
            return std::nullopt;
        }
        const auto controller = workspace()->transientTileController();
        return controller ? controller->pendingWorkspaceLayoutTarget(this, origin) : std::nullopt;
    }();
    const std::optional<RectF> targetBounds = placement ? std::optional<RectF>(placement->bounds) : workspaceTarget;
    RectF frameGeometry(pos(), clientSizeToFrameSize(m_windowGeometry.size()));
    if (fullscreen) {
        if (placement) {
            frameGeometry.moveTopLeft(placement->bounds.topLeft());
        }
    } else if (isInteractiveMove()) {
        if (configurePlacementPolicy(origin) != ConfigurePlacementPolicy::ContentOnly) {
            frameGeometry = nextInteractiveMoveGeometry(frameGeometry);
        }
    } else {
        if (placement) {
            frameGeometry = placement->gravity.apply(frameGeometry, placement->bounds);
            if (!m_isUnrestricted) {
                if (const auto anchor = confineInteractiveMove(frameGeometry)) {
                    frameGeometry.moveTopLeft(*anchor);
                }
            }
        } else if (workspaceTarget) {
            frameGeometry = preferredConfigureGravity().apply(frameGeometry, *workspaceTarget);
            if (!m_isUnrestricted) {
                if (const auto anchor = confineInteractiveMove(frameGeometry)) {
                    frameGeometry.moveTopLeft(*anchor);
                }
            }
        } else if (!acknowledgedConfigure && oldWindowGeometry != m_windowGeometry
                   && configurePlacementPolicy(origin) != ConfigurePlacementPolicy::ContentOnly) {
            // The client's own resize; an obsolete lineage keeps the window where it is (below).
            frameGeometry = m_spontaneousGravity.apply(frameGeometry, m_frameGeometry);
            if (!m_isUnrestricted) {
                if (const auto anchor = confineInteractiveMove(frameGeometry)) {
                    frameGeometry.moveTopLeft(*anchor);
                }
            }
        }
    }

    // A frame that answers a request is that request. It is put together where the window
    // stands and then moved to the configure's place, so where the output's pixel is not a
    // binary fraction its corners can be a last bit away from the rectangle the configure was
    // sent for, though it is that rectangle on the output's pixels: a restoration from a tile
    // at 542,362 came back 200.79999999999995 wide for a floating frame of 200.8 at 125%. The
    // configure's own rectangle is published then, so a restoration returns the floating
    // frame it saved bit for bit, and a tiled window stands on the frame it was admitted to.
    if (targetBounds && !fullscreen && !isInteractiveMove() && frameGeometry != *targetBounds
        && samePixels(frameGeometry, *targetBounds, targetScale())) {
        frameGeometry = *targetBounds;
    } else if (!targetBounds && !fullscreen && !isInteractiveMove() && frameGeometry != m_frameGeometry
               && samePixels(frameGeometry, m_frameGeometry, targetScale())) {
        frameGeometry = m_frameGeometry;
    }
    const bool matchesLayoutTarget = origin.layoutTransition && targetBounds
        && (frameGeometry == *targetBounds
            || (origin.kind == GeometryRequestOrigin::Kind::WorkspaceLayout
                && matchesWorkspaceLayoutFrame(frameGeometry, *targetBounds)));

    // A suspended toplevel can acknowledge a resize with a state-only commit while retaining
    // its current content size. Keep the requested size so resuming can configure it again;
    // a new attachment or changed content size still settles normally.
    const bool suspendedPreservableOrigin = origin.kind == GeometryRequestOrigin::Kind::Ordinary
        || origin.kind == GeometryRequestOrigin::Kind::OwnedGeometry
        || origin.kind == GeometryRequestOrigin::Kind::StackPlacement
        || origin.kind == GeometryRequestOrigin::Kind::LayoutStackRestore;
    const bool keepSuspendedResize = isSuspended()
        && suspendedPreservableOrigin
        && configurePlacementPolicy(origin) == ConfigurePlacementPolicy::Synchronize
        && !surface()->commitHasBufferAttachment()
        && samePixels(frameGeometry.size(), m_frameGeometry.size(), targetScale())
        && !samePixels(frameGeometry.size(), moveResizeGeometry().size(), targetScale());
    // A workspace-layout window that acknowledges a resize without attaching a new buffer
    // keeps its requested target until the matching (or mismatched) buffer commit arrives.
    const bool keepWorkspaceLayoutResize = origin.kind == GeometryRequestOrigin::Kind::WorkspaceLayout
        && targetBounds.has_value()
        && !surface()->commitHasBufferAttachment()
        && !samePixels(frameGeometry.size(), targetBounds->size(), targetScale());
    const bool synchronized = keepSuspendedResize || keepWorkspaceLayoutResize
        || synchronizeCommittedGeometry(frameGeometry, origin, generation);
    if (!configureCommitIsCurrent(generation)) {
        return;
    }
    // A refused synchronization, or an obsolete lineage, moves nothing: the content lands where the
    // window is.
    if (!synchronized || configurePlacementPolicy(origin) == ConfigurePlacementPolicy::ContentOnly) {
        frameGeometry.moveTopLeft(pos());
    }

    const RectF previousFrame = m_frameGeometry;
    const auto previousUpdate = m_geometryUpdateGeneration;
    updateGeometry(frameGeometry);
    if (!configureCommitIsCurrent(generation)) {
        return;
    }
    // A state-only commit, a mismatched buffer, or a geometry callback which issued a
    // newer request did not accept the target of this layout operation.
    if (synchronized && matchesLayoutTarget && !fullscreen) {
        notifyAcceptedLayoutTransition(origin, previousFrame, frameGeometry, previousUpdate);
        if (!configureCommitIsCurrent(generation)) {
            return;
        }
    }

    if (!content) {
        return;
    }
    const auto configureEvent = static_cast<XdgToplevelConfigure *>(lastAcknowledgedConfigure());
    const bool acknowledged = configureEvent != nullptr;
    const QPointer<Tile> tile = configureEvent ? configureEvent->tile.data() : nullptr;
    const quint64 transientGeneration = configureEvent ? configureEvent->transientOwnershipGeneration : 0;
    const auto acknowledgedOrigin = configureEvent ? configureEvent->origin : GeometryRequestOrigin{};
    handleStatesAcknowledged(content->states);
    if (!configureCommitIsCurrent(generation) || !acknowledged || configurePlacementPolicy(acknowledgedOrigin) == ConfigurePlacementPolicy::ContentOnly) {
        return;
    }
    commitTileFromConfigure(tile, transientGeneration);
}

bool XdgToplevelWindow::supportsAssignmentGeometryRequest() const
{
    // Popups keep their own placement rules; only toplevels take guarded geometry requests.
    return true;
}

bool XdgToplevelWindow::canStartTransientTileRequest(const RectF &target) const
{
    if (!m_isInitialized || !readyForPainting() || !frameGeometry().isValid() || !moveResizeGeometry().isValid()) {
        return false;
    }
    for (qreal value : {frameGeometry().x(), frameGeometry().y(), frameGeometry().width(), frameGeometry().height()}) {
        if (!std::isfinite(value)) {
            return false;
        }
    }
    return !hasPendingNativeGeometry() && !requestedTile() && !tile() && isTransientTileTargetFeasible(target);
}

bool XdgToplevelWindow::canStartOwnedResizeRequest() const
{
    return m_isInitialized && readyForPainting() && isFiniteExtent(frameGeometry())
        && !hasPendingNativeGeometry() && m_configureGravity == preferredConfigureGravity();
}

bool XdgToplevelWindow::isTransientGeometrySettled() const
{
    return m_isInitialized && readyForPainting() && !isInteractiveMoveResize() && !hasPendingNativeGeometry()
        && !isFullScreen() && !isRequestedFullScreen() && maximizeMode() == MaximizeRestore && requestedMaximizeMode() == MaximizeRestore
        && frameGeometry() == moveResizeGeometry(); // RectF: an exact comparison
}

bool XdgToplevelWindow::canPlainCommitCompleteTransientRestoration() const
{
    if (maximizeMode() != MaximizeRestore || isFullScreen() || decoration() != nextDecoration()) {
        return false;
    }
    if (!XdgSurfaceWindow::canPlainCommitCompleteTransientRestoration()) {
        return false;
    }
    for (const XdgSurfaceConfigure *configureEvent : std::as_const(m_configureEvents)) {
        if (configureEvent->origin == m_geometryRequestOrigin) {
            continue;
        }
        const auto *toplevelEvent = static_cast<const XdgToplevelConfigure *>(configureEvent);
        if ((toplevelEvent->states & (XdgToplevelInterface::State::Maximized | XdgToplevelInterface::State::FullScreen))
            || toplevelEvent->decoration.get() != decoration()) {
            return false;
        }
    }
    return true;
}

bool XdgToplevelWindow::canStartTransientRestoreRequest(const RectF &target) const
{
    // Pending admission geometry is allowed. Do not clear a pending configure gravity (one an
    // interactive resize set, kept until its next configure) or silently use it to relocate the
    // immutable floating target; unsupported backends remain refused. A pending gravity equal to
    // the preferred one (a bottom-right resize) anchors the target's top-left like the default, so
    // it relocates nothing and is not refused.
    const bool noPendingGravity = m_configureGravity == preferredConfigureGravity();
    if (m_transientOwnership && m_transientOwnership->restoreAttempt
        && (m_transientOwnership->restoreAttempt->normalizeMaximize || m_transientOwnership->restoreAttempt->normalizeFullScreen)) {
        // The attempt's mode writes clear requested fullscreen and maximize; the committed states
        // follow with the client's acknowledgement, so only the requested state is refused here.
        return noPendingGravity && !isRequestedFullScreen()
            && requestedMaximizeMode() == MaximizeRestore && isNormalWindow() && isMovable() && isResizable()
            && !isInteractiveMoveResize() && !isElectricBorderMaximizing() && isTransientClientRestoreFrameFeasible(target);
    }
    return noPendingGravity && isWorkspaceLayoutRestoreTargetFeasible(target);
}

bool XdgToplevelWindow::matchesWorkspaceLayoutFrame(const RectF &frame, const RectF &target) const
{
    if (frame == target) {
        return true;
    }
    if (isDeleted() || !surface() || !m_shellSurface) {
        return false;
    }
    const qreal scale = targetScale();
    if (!std::isfinite(scale) || scale <= 0) {
        return false;
    }
    if (!samePixels(frame.x(), target.x(), scale) || !samePixels(frame.y(), target.y(), scale)) {
        return false;
    }
    const QSizeF requestedClient = surface()->snappedSize(requestedDeviceClientSize(target.size(), scale));
    const QSizeF committedClient = surface()->snappedSize(m_shellSurface->xdgSurface()->windowGeometry().size());
    return committedClient == requestedClient
        && std::abs(std::round(frame.width() * scale) - std::round(target.width() * scale)) <= 1.0
        && std::abs(std::round(frame.height() * scale) - std::round(target.height() * scale)) <= 1.0;
}

bool XdgToplevelWindow::isTransientTileTargetFeasible(const RectF &target) const
{
    if (isDeleted() || !isNormalWindow() || !isMovable() || !isResizable() || isInteractiveMoveResize()
        || isFullScreen() || isRequestedFullScreen() || maximizeMode() != MaximizeRestore || requestedMaximizeMode() != MaximizeRestore) {
        return false;
    }
    return isTransientRestoreFrameFeasible(target);
}

bool XdgToplevelWindow::isWorkspaceLayoutRestoreTargetFeasible(const RectF &target) const
{
    if (isDeleted() || !isNormalWindow() || !isMovable() || !isResizable() || isInteractiveMoveResize()
        || isFullScreen() || isRequestedFullScreen() || maximizeMode() != MaximizeRestore || requestedMaximizeMode() != MaximizeRestore) {
        return false;
    }
    return isTransientClientRestoreFrameFeasible(target);
}

RectF XdgToplevelWindow::transientTileFrame(const RectF &tile) const
{
    return transientTileFrame(tile, false);
}

RectF XdgToplevelWindow::transientTileFrame(const RectF &tile, bool useClientHints) const
{
    const auto feasible = [this, useClientHints](const RectF &frame) {
        return useClientHints ? isTransientClientRestoreFrameFeasible(frame) : isTransientRestoreFrameFeasible(frame);
    };
    if (isDeleted() || !surface() || feasible(tile)) {
        return tile;
    }
    const qreal scale = nextTargetScale();
    const qreal clientScale = surface()->serverScale() * surface()->compositorToClientScale();
    for (qreal value : {tile.x(), tile.y(), tile.width(), tile.height(), scale, clientScale}) {
        if (!std::isfinite(value)) {
            return tile;
        }
    }
    if (tile.width() <= 0 || tile.height() <= 0 || scale <= 0 || clientScale <= 0) {
        return tile;
    }
    // Under borders off the output's pixel grid on an axis (a title bar of 50 at 133% is 66.67
    // device pixels) a request rounds the client first (requestedDeviceClientSize). The
    // device-pixel descent below starts from the tile's rounded length and rounds the client
    // from the frame, so under such borders it can settle below the largest client that fits,
    // within the slack but not the best fit: on a tile off whole logical pixels (one on the edge
    // of an output whose logical size, its mode over its scale, is not whole) or on a client
    // grid finer than a logical pixel (fractional-scale-v2). Such an axis steps down the
    // client's own grid instead, which reaches the largest fit; an axis on the grid keeps that
    // descent, one axis at a time. An axis without a fit leaves the tile as it is, which is
    // refused. A window on the grid on both axes takes the descent below, unchanged.
    QMarginsF borders;
    if (const auto decoration = nextDecoration()) {
        borders = decoration->nextState()->borders();
    }
    const bool wideOnGrid = bordersOnPixelGrid(borders.left(), borders.right(), scale);
    const bool tallOnGrid = bordersOnPixelGrid(borders.top(), borders.bottom(), scale);
    if (!wideOnGrid || !tallOnGrid) {
        const auto width = wideOnGrid ? fitLegacyTransientAxis(tile.width(), borders.left(), borders.right(), scale, clientScale)
                                      : fitClientGridTransientAxis(tile.width(), borders.left(), borders.right(), scale, clientScale);
        const auto height = tallOnGrid ? fitLegacyTransientAxis(tile.height(), borders.top(), borders.bottom(), scale, clientScale)
                                       : fitClientGridTransientAxis(tile.height(), borders.top(), borders.bottom(), scale, clientScale);
        if (!width || !height) {
            return tile;
        }
        const RectF frame(tile.topLeft(), QSizeF(*width, *height));
        return feasible(frame) ? frame : tile;
    }
    // The size a request for the tile would publish is the tile's size taken to the output's
    // pixels, to the client's grid and back (dispatchMoveResize, then the commit), and each of
    // those roundings can go up: a 892-high tile at 133% under a 50.25 title bar asks the
    // client for 842, which commits a 892.5-high frame. So the size is asked one device pixel
    // smaller on an axis for as long as its image is larger than the tile there. An image is
    // at most half a step of the client's grid and one device pixel over what was asked, which
    // bounds the steps and keeps the fit within a step of that grid and two device pixels of
    // the tile.
    // Counted in whole device pixels, so that every step is one of the grid's own numbers.
    // Bounded whatever the two scales are.
    const int steps = int(std::min(std::ceil(scale / clientScale), 64.0)) + 2;
    qreal width = std::round(tile.width() * scale);
    qreal height = std::round(tile.height() * scale);
    for (int step = 0; step <= steps && width > 0 && height > 0; ++step) {
        const QSizeF client = surface()->snappedSize(nextFrameSizeToClientSize(QSizeF(width / scale, height / scale)));
        const QSizeF image = nextClientSizeToFrameSize(snapToPixels(client, scale));
        const bool wide = image.width() > tile.width() && !samePixels(image.width(), tile.width(), scale);
        const bool tall = image.height() > tile.height() && !samePixels(image.height(), tile.height(), scale);
        if (!wide && !tall) {
            // Inside the tile. Not reachable only where the client's size limits say so: a
            // minimum above the tile, or a maximum below it. The fit is the tile's size on
            // the window's pixels, never a smaller window in a corner of the tile (the
            // request's frame is checked against the tile by that nearness,
            // isTransientTileFrame), so such a tile is refused, as it was.
            const RectF frame(tile.topLeft(), image);
            return feasible(frame) ? frame : tile;
        }
        if (wide) {
            --width;
        }
        if (tall) {
            --height;
        }
    }
    return tile;
}

std::optional<qreal> XdgToplevelWindow::fitLegacyTransientAxis(qreal tile, qreal leading, qreal trailing, qreal scale, qreal clientScale)
{
    // One axis of the device-pixel descent in transientTileFrame, in the same budget and the
    // same order of arithmetic: the frame length less the borders (QSizeF::shrunkBy), to the
    // client's grid (SurfaceInterface::snappedSize), to the output's pixels and decorated again
    // (QSizeF::grownBy). Every step of that loop works per axis, and it steps an axis only while
    // that axis is over the tile, so an axis settles here where it settles there. Keep the two
    // in step. A client of no length is no fit; that loop's frame for it is never feasible.
    const int steps = int(std::min(std::ceil(scale / clientScale), 64.0)) + 2;
    qreal length = std::round(tile * scale);
    for (int step = 0; step <= steps && length > 0; ++step) {
        const qreal client = std::round((length / scale - leading - trailing) * clientScale) / clientScale;
        if (client <= 0) {
            return std::nullopt;
        }
        const qreal image = snapToPixels(client, scale) + leading + trailing;
        if (!(image > tile && !samePixels(image, tile, scale))) {
            return image;
        }
        --length;
    }
    return std::nullopt;
}

std::optional<qreal> XdgToplevelWindow::fitClientGridTransientAxis(qreal tile, qreal leading, qreal trailing, qreal scale, qreal clientScale)
{
    // Whole steps of the client's grid down from just above the client the tile asks for (a
    // device pixel and a step over it), each counted as an integer: a length stepped down by
    // repeated subtraction drifts off that grid and decorates to a frame no commit gives. The
    // start is about a device pixel and a step and a half over the best fit at most, which
    // bounds the count; the cap makes an absurd ratio of the two scales a refusal, never a long loop.
    const int steps = int(std::min(std::ceil(2 * clientScale / scale), 64.0)) + 4;
    const qreal start = std::round((clientFirstDeviceLength(tile, leading, trailing, scale) + 1 / scale) * clientScale);
    if (!std::isfinite(start) || std::abs(start) >= qreal(qint64(1) << 53)) {
        return std::nullopt;
    }
    qint64 count = qint64(start) + 1;
    for (int step = 0; step <= steps && count >= 1; ++step) {
        const qreal image = snapToPixels(count / clientScale, scale) + leading + trailing;
        if (!(image > tile && !samePixels(image, tile, scale))) {
            return image;
        }
        --count;
    }
    return std::nullopt;
}

RectF XdgToplevelWindow::transientFloatingImage(const RectF &floating) const
{
    // The frame itself wherever the window reaches it: on the output it was taken on, and on
    // any other whose pixels it is on.
    if (isDeleted() || !surface() || isTransientClientRestoreFrameFeasible(floating)) {
        return floating;
    }
    const qreal scale = nextTargetScale();
    const qreal clientScale = surface()->serverScale() * surface()->compositorToClientScale();
    for (qreal value : {floating.x(), floating.y(), floating.width(), floating.height(), scale, clientScale}) {
        if (!std::isfinite(value)) {
            return floating;
        }
    }
    if (floating.width() <= 0 || floating.height() <= 0 || scale <= 0 || clientScale <= 0) {
        return floating;
    }
    // What a request for the frame publishes (dispatchMoveResize, then the commit): the client
    // size it asks for (requestedDeviceClientSize), to the client's grid and back. The corner
    // stays. If cross-scale rounding pushes a boundary frame by at most one client grid step past
    // minSize/maxSize, clamp back to the nearest valid client grid size. Where even that is not
    // reachable the frame is left as it is.
    const QSizeF client = surface()->snappedSize(requestedDeviceClientSize(floating.size(), scale));
    const RectF image(floating.topLeft(), nextClientSizeToFrameSize(snapToPixels(client, scale)));
    if (isTransientClientRestoreFrameFeasible(image)) {
        return image;
    }
    const QSizeF constrained = constrainClientSize(client);
    if (constrained != client) {
        const QSizeF rawClient = nextFrameSizeToClientSize(floating.size());
        const qreal step = 1.0 / clientScale;
        const bool widthCrossedBySnap = constrained.width() == client.width()
            || (std::abs(rawClient.width() - constrained.width()) < 0.5
                && std::abs(constrained.width() - client.width()) <= step + 1.0 / 1024);
        const bool heightCrossedBySnap = constrained.height() == client.height()
            || (std::abs(rawClient.height() - constrained.height()) < 0.5
                && std::abs(constrained.height() - client.height()) <= step + 1.0 / 1024);
        if (widthCrossedBySnap && heightCrossedBySnap) {
            const QSizeF clamped = surface()->snappedSize(constrained);
            const RectF clampedImage(floating.topLeft(), nextClientSizeToFrameSize(snapToPixels(clamped, scale)));
            if (isTransientClientRestoreFrameFeasible(clampedImage)) {
                return clampedImage;
            }
        }
    }
    return floating;
}

bool XdgToplevelWindow::isTransientTileFrame(const RectF &frame, const RectF &tile) const
{
    if (Window::isTransientTileFrame(frame, tile)) {
        return true;
    }
    if (isDeleted() || !surface() || frame.x() != tile.x() || frame.y() != tile.y()) {
        return false;
    }
    const qreal scale = nextTargetScale();
    const qreal clientScale = surface()->serverScale() * surface()->compositorToClientScale();
    if (!std::isfinite(scale) || !std::isfinite(clientScale) || scale <= 0 || clientScale <= 0) {
        return false;
    }
    // A fit is short of its tile by less than a step of the client's grid and two device
    // pixels on an axis (transientTileFrame).
    const qreal slack = 1 / clientScale + 2 / scale;
    const auto fits = [scale, slack](qreal size, qreal extent) {
        return (size <= extent || samePixels(size, extent, scale)) && extent - size < slack;
    };
    return fits(frame.width(), tile.width()) && fits(frame.height(), tile.height());
}

bool XdgToplevelWindow::isTransientRestoreFrameFeasible(const RectF &target) const
{
    if (isDeleted() || !surface()) {
        return false;
    }
    for (qreal value : {target.x(), target.y(), target.width(), target.height()}) {
        if (!std::isfinite(value)) {
            return false;
        }
    }
    if (target.width() <= 0 || target.height() <= 0) {
        return false;
    }
    // Every comparison here is of sizes on the output's pixels (samePixels): the target's is
    // read back from a rectangle, the others are computed on the grid.
    const qreal scale = nextTargetScale();
    if (!std::isfinite(scale) || scale <= 0) {
        return false;
    }
    if (!samePixels(constrainFrameSize(target.size()), target.size(), scale)) {
        return false;
    }
    // The size a configure can carry is on the client's own grid (whole logical pixels without
    // fractional-scale-v2), and the client size under this frame need not be on it: a title bar
    // snapped to the output's pixels leaves a fractional client height under a whole frame. The
    // frame is reachable when the round trip lands on it - the client size a request for it asks
    // for (requestedDeviceClientSize), snapped back to the output's pixels and decorated again -
    // which is the path a geometry request takes (moveResizeInternal, then the commit's
    // clientGeometry). The round trip alone decides. Under borders on the output's pixel grid it
    // always lands on that grid, so a frame off the grid fails it as it failed the separate grid
    // check this replaces; under borders off the grid every committed frame is off it too, and
    // is reachable all the same.
    const auto client = surface()->snappedSize(requestedDeviceClientSize(target.size(), scale));
    if (!std::isfinite(client.width()) || !std::isfinite(client.height()) || client.width() <= 0 || client.height() <= 0) {
        return false;
    }
    const auto roundTrip = nextClientSizeToFrameSize(snapToPixels(client, scale));
    return samePixels(roundTrip, target.size(), scale);
}

bool XdgToplevelWindow::isTransientClientRestoreFrameFeasible(const RectF &target) const
{
    if (isDeleted() || !surface()) {
        return false;
    }
    for (qreal value : {target.x(), target.y(), target.width(), target.height()}) {
        if (!std::isfinite(value)) {
            return false;
        }
    }
    if (target.width() <= 0 || target.height() <= 0) {
        return false;
    }
    const qreal scale = nextTargetScale();
    if (!std::isfinite(scale) || scale <= 0) {
        return false;
    }
    // A floating window at its client minSize or maxSize can commit at a device-snapped frame
    // slightly outside [minSize, maxSize] in logical pixels (for example 817 -> 816.75 or
    // 818 -> 818.25 at 4/3). Validate size hints on the snapped client size that configure
    // actually sends, while still requiring the exact frame round trip.
    const QSizeF client = surface()->snappedSize(requestedDeviceClientSize(target.size(), scale));
    if (!std::isfinite(client.width()) || !std::isfinite(client.height()) || client.width() <= 0 || client.height() <= 0) {
        return false;
    }
    if (constrainClientSize(client) != client) {
        return false;
    }
    const QSizeF roundTrip = nextClientSizeToFrameSize(snapToPixels(client, scale));
    return samePixels(roundTrip, target.size(), scale);
}

std::function<bool()> XdgToplevelWindow::transientRestoreStateConstraint(const RectF &target, bool normalizeMaximize, bool geometryReady) const
{
    const auto maximizeRevision = m_requestedMaximizeRevision;
    const auto fullscreenRevision = m_requestedFullScreenRevision;
    const auto intentRevision = m_fullScreenIntentRevision;
    const auto mode = m_requestedMaximizeMode;
    const QPointer<LogicalOutput> requestedOutput = m_fullScreenRequestedOutput;
    const bool hadRequestedOutput = bool(requestedOutput);
    const auto exhausted = std::numeric_limits<quint64>::max();
    const auto stateCurrent = [this, maximizeRevision, fullscreenRevision, intentRevision, mode, requestedOutput, hadRequestedOutput, exhausted]() {
        return !isDeleted() && maximizeRevision != exhausted && fullscreenRevision != exhausted && intentRevision != exhausted
            && m_requestedMaximizeRevision == maximizeRevision && m_requestedFullScreenRevision == fullscreenRevision
            && m_fullScreenIntentRevision == intentRevision && m_requestedMaximizeMode == mode
            && (hadRequestedOutput ? requestedOutput && m_fullScreenRequestedOutput == requestedOutput : m_fullScreenRequestedOutput.isNull());
    };
    if (!normalizeMaximize) {
        return [this, target, stateCurrent]() {
            return stateCurrent() && isWorkspaceLayoutRestoreTargetFeasible(target);
        };
    }
    const QPointer<KDecoration3::Decoration> decoration = m_nextDecoration.get();
    const bool hadDecoration = bool(decoration);
    if (hadDecoration && (!decoration->nextState() || !m_nextDecorationState)) {
        return {};
    }
    const auto policy = decorationPolicy();
    const auto minimumHint = m_minimumSize;
    const auto maximumHint = m_maximumSize;
    const auto ruleMinimum = ruleCheckedMinimumSize();
    const auto ruleMaximum = ruleCheckedMaximumSize();
    const auto minimum = minSize();
    const auto maximum = maxSize();
    const auto scale = nextTargetScale();
    const QPointer<LogicalOutput> output = moveResizeOutput();
    const auto outputScale = output ? output->scale() : 0;
    const auto borders = decoration ? decoration->nextState()->borders() : QMarginsF();
    // A fullscreen-capable attempt judges movability and resizability for the state after its
    // mode write; every re-seal after that write captures false here and uses the plain
    // predicates again.
    const bool fullScreenExit = m_isRequestedFullScreen;
    return [this, target, stateCurrent, decoration, hadDecoration, policy, minimumHint, maximumHint, ruleMinimum, ruleMaximum,
            minimum, maximum, scale, output, outputScale, borders, geometryReady, fullScreenExit]() {
        if (!stateCurrent() || !isNormalWindow()
            || (fullScreenExit ? !isMovableWithoutFullScreen() : !isMovable())
            || (fullScreenExit ? !isResizableWithoutFullScreen() : !isResizable())
            || isInteractiveMoveResize() || isElectricBorderMaximizing() || m_configureGravity != preferredConfigureGravity()
            || options->borderlessMaximizedWindows() || rules()->checkMaximize(MaximizeRestore) != MaximizeRestore
            || decorationPolicy() != policy || rules()->checkDecorationPolicy(policy) != policy
            || m_minimumSize != minimumHint || m_maximumSize != maximumHint
            || ruleCheckedMinimumSize() != ruleMinimum || ruleCheckedMaximumSize() != ruleMaximum
            || !output || moveResizeOutput() != output || nextTargetScale() != scale || output->scale() != outputScale || scale != outputScale
            || (hadDecoration ? !decoration || m_nextDecoration.get() != decoration.data() : bool(m_nextDecoration))) {
            return false;
        }
        if (!geometryReady) {
            // Requested fullscreen is the state a fullscreen-capable attempt normalizes away; its
            // writers' revisions are bound above, and the ready check below requires it cleared.
            return true;
        }
        if (isRequestedFullScreen() || requestedMaximizeMode() != MaximizeRestore || minSize() != minimum || maxSize() != maximum) {
            return false;
        }
        if (decoration) {
            if (!decoration->nextState() || !m_nextDecorationState || decoration->nextState()->borders() != borders
                || m_nextDecorationState->borders() != borders) {
                return false;
            }
        } else if (m_nextDecorationState) {
            return false;
        }
        return isTransientClientRestoreFrameFeasible(target);
    };
}

Window::TransientRestoreClaim XdgToplevelWindow::claimTransientRestoreWithMaximizeNormalization(quint64 generation)
{
    const auto exhausted = std::numeric_limits<quint64>::max();
    const bool normalizeFullScreen = m_isRequestedFullScreen;
    if (!transientOwnershipIsCurrent(generation) || changeMaximizeRecursion
        || (m_requestedMaximizeMode != MaximizeRestore && m_requestedMaximizeRevision >= exhausted - 1)
        || (normalizeFullScreen && (m_requestedFullScreenRevision >= exhausted - 1 || m_fullScreenIntentRevision >= exhausted - 2))
        // A rule keeping the window fullscreen leaves nothing to restore; the owned release
        // refuses the same exit, and a window that cannot go fullscreen again cannot own one.
        || (normalizeFullScreen && (!isFullScreenable() || rules()->checkFullScreen(false)))
        || m_geometryRequestGeneration >= exhausted - 1 || m_geometryUpdateGeneration >= exhausted - 1
        || m_placementContinuationRevision >= exhausted - assignmentPlacementBudget
        || decoration() != m_nextDecoration.get()) {
        return {};
    }
    const RectF target = m_transientOwnership->floating;
    auto state = transientRestoreStateConstraint(target, true, false);
    if (!state || !state()) {
        return {};
    }
    // While fullscreen or maximized a server-side window's decoration is not the one A will use,
    // so only the necessary extent checks run; the exact frame feasibility is sealed once the
    // attempt's own decoration configuration has settled. A fullscreen window may have no
    // decoration right now and still get one back on exit (a server or shadow decoration carries
    // borders; none and client decorations do not), as the owned fullscreen plan reads it.
    const auto exitDecorationMode = preferredDecorationMode(false);
    const bool decorationChanges = normalizeFullScreen
        && (exitDecorationMode == DecorationMode::Server || exitDecorationMode == DecorationMode::Shadow);
    if (!decorationChanges && (!m_nextDecoration || m_requestedMaximizeMode == MaximizeRestore)) {
        if (!isTransientClientRestoreFrameFeasible(target)) {
            return {};
        }
    } else {
        const qreal scale = nextTargetScale();
        if (!isFiniteExtent(target) || !std::isfinite(scale) || scale <= 0
            || belowPixels(target.width(), snapToPixels(minSize().width(), scale), scale)
            || belowPixels(target.height(), snapToPixels(minSize().height(), scale), scale)
            || !samePixels(snapToPixels(target.size(), scale), target.size(), scale)) {
            // Maximized or fullscreen borders are not the borders that A will use. These are only necessary
            // checks; exact frame/client feasibility follows the same-decoration response.
            return {};
        }
    }
    return claimTransientRestoreWithState(generation, true, normalizeFullScreen, std::move(state));
}

Window::AssignmentStepResult XdgToplevelWindow::normalizeTransientRestore(AssignmentStepResult continuation, quint64 generation, quint64 sequence)
{
    if (continuation.outcome != AssignmentStepOutcome::AppliedCurrent || !assignmentResultIsCurrent(continuation)
        || !transientRestoreOperationIsCurrent(generation, sequence)
        || (m_transientOwnership->restoreAttempt->normalizeMaximize && changeMaximizeRecursion)) {
        continuation.outcome = AssignmentStepOutcome::Superseded;
        continuation.checkpoint.reset();
        return continuation;
    }
    if (!m_transientOwnership->restoreAttempt->normalizeMaximize) {
        return Window::normalizeTransientRestore(std::move(continuation), generation, sequence);
    }
    const RectF target = m_transientOwnership->floating;
    const MaximizeMode oldMode = m_requestedMaximizeMode;
    const auto current = [&]() {
        return assignmentResultIsCurrent(continuation) && transientRestoreOperationIsCurrent(generation, sequence);
    };
    const auto supersede = [&]() {
        continuation.outcome = AssignmentStepOutcome::Superseded;
        continuation.checkpoint.reset();
    };
    if (m_transientOwnership->restoreAttempt->normalizeFullScreen && isRequestedFullScreen()) {
        // The fullscreen exit under the explicit attempt, bounded like the owned exit: the
        // requested-state write with its own publication obligation, then the decoration
        // configuration (plugin code; the returning decoration is created or reconfigured here).
        // Each boundary re-seals the captured state and revalidates; a newer intent found at a
        // boundary supersedes without legacy fallthrough.
        writeRequestedFullScreen(false);
        const auto fullScreenRevision = m_requestedFullScreenRevision;
        const auto publishFullScreen = qScopeGuard([this, fullScreenRevision]() {
            if (!isDeleted() && m_requestedFullScreenRevision == fullScreenRevision) {
                doSetFullScreen();
            }
        });
        m_transientOwnership->restoreAttempt->stateIsCurrent = transientRestoreStateConstraint(target, true, false);
        if (!current()) {
            supersede();
            return continuation;
        }
        configureDecoration();
        m_transientOwnership->restoreAttempt->stateIsCurrent = transientRestoreStateConstraint(target, true, false);
        if (!current()) {
            supersede();
            return continuation;
        }
        // The exit's requested output no longer applies; the owned and legacy exits clear it the
        // same way, and the intent headroom reserved at the claim covers this second write.
        writeFullScreenRequestedOutput(nullptr);
        m_transientOwnership->restoreAttempt->stateIsCurrent = transientRestoreStateConstraint(target, true, false);
        if (!current()) {
            supersede();
            return continuation;
        }
    }
    if (oldMode != MaximizeRestore) {
        Q_EMIT maximizedAboutToChange(MaximizeRestore);
        if (!current()) {
            supersede();
            return continuation;
        }
        writeRequestedMaximizeMode(MaximizeRestore);
        const auto revision = m_requestedMaximizeRevision;
        const auto publish = qScopeGuard([this, revision]() {
            if (!isDeleted() && m_requestedMaximizeRevision == revision) {
                doSetMaximized();
            }
        });
        // This writer invokes no callbacks. Replace only its own expected revision before
        // notifying the decoration; the original checkpoint and other bindings still apply.
        m_transientOwnership->restoreAttempt->stateIsCurrent = transientRestoreStateConstraint(target, true, false);
        if (!current()) {
            supersede();
            return continuation;
        }
        if (m_nextDecoration) {
            const QPointer<KDecoration3::DecoratedWindow> decorated = m_nextDecoration->window();
            changeMaximizeRecursion = true;
            const auto recursion = qScopeGuard([this]() {
                changeMaximizeRecursion = false;
            });
            const auto decorationCurrent = [&]() {
                return current() && decorated && m_nextDecoration && m_nextDecoration->window() == decorated.data();
            };
            if (oldMode & MaximizeVertical) {
                Q_EMIT decorated->maximizedVerticallyChanged(false);
                if (!decorationCurrent()) {
                    supersede();
                    return continuation;
                }
            }
            if (oldMode & MaximizeHorizontal) {
                Q_EMIT decorated->maximizedHorizontallyChanged(false);
                if (!decorationCurrent()) {
                    supersede();
                    return continuation;
                }
            }
            if (oldMode == MaximizeFull) {
                Q_EMIT decorated->maximizedChanged(false);
                if (!decorationCurrent()) {
                    supersede();
                    return continuation;
                }
            }
        }
    }
    // No plugin is created here. Seal actual, agreeing border values after the bounded
    // same-decoration response, never a recaptured rectangle or stale callback's state.
    if (!current()) {
        supersede();
        return continuation;
    }
    auto ready = transientRestoreStateConstraint(target, true, true);
    if (!ready || !ready()) {
        supersede();
        return continuation;
    }
    m_transientOwnership->restoreAttempt->stateIsCurrent = std::move(ready);
    return continuation;
}

void XdgToplevelWindow::doMinimize()
{
    if (m_isInitialized) {
        if (isMinimized()) {
            workspace()->activateNextWindow(this);
        }
    }
    workspace()->updateMinimizedOfTransients(this);
}

void XdgToplevelWindow::doSetActive()
{
    if (isActive()) {
        m_nextStates |= XdgToplevelInterface::State::Activated;
    } else {
        m_nextStates &= ~XdgToplevelInterface::State::Activated;
    }

    scheduleConfigure();
}

void XdgToplevelWindow::doSetFullScreen()
{
    if (isRequestedFullScreen()) {
        m_nextStates |= XdgToplevelInterface::State::FullScreen;
    } else {
        m_nextStates &= ~XdgToplevelInterface::State::FullScreen;
    }

    scheduleConfigure();
}

void XdgToplevelWindow::doSetMaximized()
{
    if (requestedMaximizeMode() & MaximizeHorizontal) {
        m_nextStates |= XdgToplevelInterface::State::MaximizedHorizontal;
    } else {
        m_nextStates &= ~XdgToplevelInterface::State::MaximizedHorizontal;
    }

    if (requestedMaximizeMode() & MaximizeVertical) {
        m_nextStates |= XdgToplevelInterface::State::MaximizedVertical;
    } else {
        m_nextStates &= ~XdgToplevelInterface::State::MaximizedVertical;
    }

    scheduleConfigure();
}

void XdgToplevelWindow::doSetQuickTileMode()
{
    const Qt::Edges anchors = requestedTile() ? requestedTile()->anchors() : Qt::Edges();

    if (anchors & Qt::LeftEdge) {
        m_nextStates |= XdgToplevelInterface::State::TiledLeft;
    } else {
        m_nextStates &= ~XdgToplevelInterface::State::TiledLeft;
    }

    if (anchors & Qt::RightEdge) {
        m_nextStates |= XdgToplevelInterface::State::TiledRight;
    } else {
        m_nextStates &= ~XdgToplevelInterface::State::TiledRight;
    }

    if (anchors & Qt::TopEdge) {
        m_nextStates |= XdgToplevelInterface::State::TiledTop;
    } else {
        m_nextStates &= ~XdgToplevelInterface::State::TiledTop;
    }

    if (anchors & Qt::BottomEdge) {
        m_nextStates |= XdgToplevelInterface::State::TiledBottom;
    } else {
        m_nextStates &= ~XdgToplevelInterface::State::TiledBottom;
    }

    scheduleConfigure();
}

bool XdgToplevelWindow::doStartInteractiveMoveResize()
{
    m_isUnrestricted = isUnrestrictedInteractiveMoveResize();

    if (interactiveMoveResizeGravity() != Gravity::Center) {
        m_configureGravity = interactiveMoveResizeGravity();
        m_nextStates |= XdgToplevelInterface::State::Resizing;
        scheduleConfigure();
    }
    return true;
}

void XdgToplevelWindow::doFinishInteractiveMoveResize()
{
    if (m_nextStates & XdgToplevelInterface::State::Resizing) {
        m_nextStates &= ~XdgToplevelInterface::State::Resizing;
        scheduleConfigure();
    }
}

void XdgToplevelWindow::doSetSuspended()
{
    if (isSuspended()) {
        m_nextStates |= XdgToplevelInterface::State::Suspended;
    } else {
        m_nextStates &= ~XdgToplevelInterface::State::Suspended;
    }

    scheduleConfigure();
}

void XdgToplevelWindow::doSetNextTargetScale()
{
    if (isDeleted()) {
        return;
    }
    if (m_isInitialized) {
        scheduleConfigure();
    }
}

void XdgToplevelWindow::doSetPreferredBufferTransform()
{
    if (isDeleted()) {
        return;
    }
    if (m_isInitialized) {
        scheduleConfigure();
    }
}

void XdgToplevelWindow::doSetPreferredColorDescription()
{
    if (isDeleted()) {
        return;
    }
    if (m_isInitialized) {
        scheduleConfigure();
    }
}

void XdgToplevelWindow::takeFocus()
{
    sendPing(PingReason::FocusWindow);
}

bool XdgToplevelWindow::wantsInput() const
{
    return rules()->checkAcceptFocus(acceptsFocus());
}

bool XdgToplevelWindow::acceptsFocus() const
{
    if (m_plasmaShellSurface) {
        if (m_plasmaShellSurface->role() == PlasmaShellSurfaceInterface::Role::OnScreenDisplay || m_plasmaShellSurface->role() == PlasmaShellSurfaceInterface::Role::ToolTip) {
            return false;
        }
        switch (m_plasmaShellSurface->role()) {
        case PlasmaShellSurfaceInterface::Role::Notification:
        case PlasmaShellSurfaceInterface::Role::CriticalNotification:
        case PlasmaShellSurfaceInterface::Role::Panel:
            return m_plasmaShellSurface->panelTakesFocus();
        default:
            break;
        }
    }
    return !isDeleted() && readyForPainting();
}

void XdgToplevelWindow::handleWindowTitleChanged()
{
    setCaption(m_shellSurface->title());
}

void XdgToplevelWindow::handleAppIdChanged()
{
    QString applicationId = m_shellSurface->appId();
    const auto sandboxAppId = m_surface->client()->securityContextAppId();
    if (!sandboxAppId.isEmpty() && !applicationId.startsWith(sandboxAppId)) {
        // If the app ID isn't the same as, or not an extension of the actual
        // app id, then the application is almost certainly buggy.
        // Override it to make at least activation work properly.
        applicationId = sandboxAppId;
    }
    setResourceClass(resourceName(), applicationId);
    if (shellSurface()->isConfigured()) {
        evaluateWindowRules();
    }
    setDesktopFileName(applicationId);
}

void XdgToplevelWindow::handleWindowMenuRequested(SeatInterface *seat, const QPointF &surfacePos, quint32 serial)
{
    performMousePressCommand(Options::MouseOperationsMenu, mapFromLocal(surfacePos));
}

void XdgToplevelWindow::handleMoveRequested(SeatInterface *seat, quint32 serial)
{
    if (isMovable()) {
        if (const auto anchor = input()->implicitGrabPositionBySerial(seat, serial)) {
            performMousePressCommand(Options::MouseMove, *anchor);
        }
    } else {
        qCDebug(KWIN_CORE) << this << "is immovable, ignoring the move request";
    }
}

void XdgToplevelWindow::handleResizeRequested(SeatInterface *seat, Gravity gravity, quint32 serial)
{
    const auto anchor = input()->implicitGrabPositionBySerial(seat, serial);
    if (!anchor) {
        return;
    }
    if (!isResizable()) {
        return;
    }
    if (isInteractiveMoveResize()) {
        finishInteractiveMoveResize(false);
    }
    setInteractiveMoveResizePointerButtonDown(true);
    setInteractiveMoveResizeAnchor(*anchor);
    setInteractiveMoveResizeModifiers(Qt::KeyboardModifiers());
    const qreal offsetX = width() > 0 ? (anchor->x() - x()) / width() : 0.0;
    const qreal offsetY = height() > 0 ? (anchor->y() - y()) / height() : 0.0;
    setInteractiveMoveOffset(QPointF(offsetX, offsetY)); // map from global
    setUnrestrictedInteractiveMoveResize(false);
    setInteractiveMoveResizeGravity(gravity);
    if (!startInteractiveMoveResize()) {
        setInteractiveMoveResizePointerButtonDown(false);
    }
    updateInteractiveMoveResizeCursor();
}

void XdgToplevelWindow::handleStatesAcknowledged(const XdgToplevelInterface::States &states)
{
    const auto generation = configureCommitGeneration();
    MaximizeMode maximizeMode = MaximizeRestore;
    if (states & XdgToplevelInterface::State::MaximizedHorizontal) {
        maximizeMode = MaximizeMode(maximizeMode | MaximizeHorizontal);
    }
    if (states & XdgToplevelInterface::State::MaximizedVertical) {
        maximizeMode = MaximizeMode(maximizeMode | MaximizeVertical);
    }
    // A nested ACK can supersede partially applied content before acknowledgedStates is
    // written. Compare the actual committed modes, not only that older aggregate snapshot.
    if (this->maximizeMode() != maximizeMode) {
        updateMaximizeMode(maximizeMode);
        if (!configureCommitIsCurrent(generation)) {
            return;
        }
    }
    if (isFullScreen() != states.testFlag(XdgToplevelInterface::State::FullScreen)) {
        updateFullScreenMode(states & XdgToplevelInterface::State::FullScreen);
        if (!configureCommitIsCurrent(generation)) {
            return;
        }
    }

    m_acknowledgedStates = states;
}

void XdgToplevelWindow::handleMaximizeRequested()
{
    if (isDeleted()) {
        return;
    }
    ref();
    const auto lifetime = qScopeGuard([this]() {
        unref();
    });
    if (m_isInitialized) {
        maximize(MaximizeFull);
        if (!isDeleted()) {
            scheduleConfigure();
        }
    } else {
        m_initialStates |= XdgToplevelInterface::State::Maximized;
    }
}

void XdgToplevelWindow::handleUnmaximizeRequested()
{
    if (isDeleted()) {
        return;
    }
    ref();
    const auto lifetime = qScopeGuard([this]() {
        unref();
    });
    if (m_isInitialized) {
        maximize(MaximizeRestore);
        if (!isDeleted()) {
            scheduleConfigure();
        }
    } else {
        m_initialStates &= ~XdgToplevelInterface::State::Maximized;
    }
}

void XdgToplevelWindow::handleFullscreenRequested(OutputInterface *output)
{
    if (isDeleted()) {
        return;
    }
    ref();
    const auto lifetime = qScopeGuard([this]() {
        unref();
    });
    writeFullScreenRequestedOutput(output ? output->handle() : nullptr);
    if (m_isInitialized) {
        setFullScreen(true);
        if (!isDeleted()) {
            scheduleConfigure();
        }
    } else {
        m_initialStates |= XdgToplevelInterface::State::FullScreen;
    }
}

void XdgToplevelWindow::handleUnfullscreenRequested()
{
    if (isDeleted()) {
        return;
    }
    ref();
    const auto lifetime = qScopeGuard([this]() {
        unref();
    });
    writeFullScreenRequestedOutput(nullptr);
    if (m_isInitialized) {
        setFullScreen(false);
        if (!isDeleted()) {
            scheduleConfigure();
        }
    } else {
        m_initialStates &= ~XdgToplevelInterface::State::FullScreen;
    }
}

void XdgToplevelWindow::handleMinimizeRequested()
{
    setMinimized(true);
}

void XdgToplevelWindow::handleTransientForChanged()
{
    SurfaceInterface *transientForSurface = nullptr;
    if (XdgToplevelInterface *parentToplevel = m_shellSurface->parentXdgToplevel()) {
        transientForSurface = parentToplevel->surface();
    }
    if (!transientForSurface) {
        transientForSurface = waylandServer()->findForeignTransientForSurface(surface());
    }
    Window *transientForWindow = waylandServer()->findWindow(transientForSurface);
    if (transientForWindow != transientFor()) {
        if (transientFor()) {
            transientFor()->removeTransient(this);
        }
        if (transientForWindow) {
            transientForWindow->addTransient(this);
        }
        setTransientFor(transientForWindow);
    }
    m_isTransient = transientForWindow;
}

void XdgToplevelWindow::handleForeignTransientForChanged(SurfaceInterface *child)
{
    if (surface() == child) {
        handleTransientForChanged();
    }
}

void XdgToplevelWindow::handlePingTimeout(quint32 serial)
{
    auto pingIt = m_pings.find(serial);
    if (pingIt == m_pings.end()) {
        return;
    }
    if (pingIt.value() == PingReason::CloseWindow) {
        qCDebug(KWIN_CORE) << "Final ping timeout on a close attempt, asking to kill:" << caption();

        if (!m_killPrompt) {
            m_killPrompt = std::make_unique<KillPrompt>(this);
        }
        if (!m_killPrompt->isRunning()) {
            m_killPrompt->start();
        }
    }
}

void XdgToplevelWindow::handlePingDelayed(quint32 serial)
{
    auto it = m_pings.find(serial);
    if (it != m_pings.end()) {
        qCDebug(KWIN_CORE) << "First ping timeout:" << caption();
        setUnresponsive(true);
    }
}

void XdgToplevelWindow::handlePongReceived(quint32 serial)
{
    if (m_pings.remove(serial)) {
        setUnresponsive(false);
        if (m_killPrompt) {
            m_killPrompt->quit();
        }
    }
}

void XdgToplevelWindow::handleMaximumSizeChanged()
{
    m_maximumSize = m_shellSurface->maximumSize();
    updateCapabilities();
    Q_EMIT maximizeableChanged(isMaximizable());
}

void XdgToplevelWindow::handleMinimumSizeChanged()
{
    m_minimumSize = m_shellSurface->minimumSize();
    updateCapabilities();
    Q_EMIT maximizeableChanged(isMaximizable());
}

void XdgToplevelWindow::sendPing(PingReason reason)
{
    XdgShellInterface *shell = m_shellSurface->shell();
    XdgSurfaceInterface *surface = m_shellSurface->xdgSurface();

    const quint32 serial = shell->ping(surface);
    m_pings.insert(serial, reason);
}

std::optional<QPointF> XdgToplevelWindow::initialPosition(const std::optional<XdgToplevelSessionData> &session) const
{
    if (session) {
        if (session->position && workspace()->outputLayoutId() == session->outputLayoutId) {
            return session->position.value();
        }
    }
    return std::nullopt;
}

QSizeF XdgToplevelWindow::initialSize(const std::optional<XdgToplevelSessionData> &session) const
{
    if (session) {
        if (const auto size = session->size) {
            return size.value();
        }
    }
    return QSizeF();
}

bool XdgToplevelWindow::initialKeepAbove(const std::optional<XdgToplevelSessionData> &session) const
{
    if (session) {
        if (const auto keepAbove = session->keepAbove) {
            return keepAbove.value();
        }
    }
    return keepAbove();
}

bool XdgToplevelWindow::initialKeepBelow(const std::optional<XdgToplevelSessionData> &session) const
{
    if (session) {
        if (const auto keepBelow = session->keepBelow) {
            return keepBelow.value();
        }
    }
    return keepBelow();
}

bool XdgToplevelWindow::initialSkipSwitcher(const std::optional<XdgToplevelSessionData> &session) const
{
    if (session) {
        if (const auto skipSwitcher = session->skipSwitcher) {
            return skipSwitcher.value();
        }
    }
    return skipSwitcher();
}

bool XdgToplevelWindow::initialSkipPager(const std::optional<XdgToplevelSessionData> &session) const
{
    if (session) {
        if (const auto skipPager = session->skipPager) {
            return skipPager.value();
        }
    }
    return skipPager();
}

bool XdgToplevelWindow::initialSkipTaskbar(const std::optional<XdgToplevelSessionData> &session) const
{
    if (session) {
        if (const auto skipTaskbar = session->skipTaskbar) {
            return skipTaskbar.value();
        }
    }
    return skipTaskbar();
}

MaximizeMode XdgToplevelWindow::initialMaximizeMode(const std::optional<XdgToplevelSessionData> &session) const
{
    // We prefer set_maximized() requests over maximized state stored in the session.
    if (m_initialStates & XdgToplevelInterface::State::Maximized) {
        MaximizeMode maximizeMode = MaximizeRestore;
        if (m_initialStates & XdgToplevelInterface::State::MaximizedHorizontal) {
            maximizeMode = MaximizeMode(maximizeMode | MaximizeHorizontal);
        }
        if (m_initialStates & XdgToplevelInterface::State::MaximizedVertical) {
            maximizeMode = MaximizeMode(maximizeMode | MaximizeVertical);
        }
        return maximizeMode;
    }
    if (session) {
        if (const auto maximizeMode = session->maximizeMode) {
            return maximizeMode.value();
        }
    }
    if (isPlaceable()) {
        const RectF area = workspace()->clientArea(PlacementArea, this, workspace()->activeOutput());
        if (const auto placement = workspace()->placement()->place(this, area)) {
            if (const auto maximizeMode = std::get_if<MaximizeMode>(&*placement)) {
                return *maximizeMode;
            }
        }
    }
    return MaximizeRestore;
}

bool XdgToplevelWindow::initialFullScreenMode(const std::optional<XdgToplevelSessionData> &session) const
{
    // We prefer set_fullscreen() requests over fullscreen state stored in the session.
    if (m_initialStates & XdgToplevelInterface::State::FullScreen) {
        return m_initialStates & XdgToplevelInterface::State::FullScreen;
    }
    if (session) {
        if (const auto fullscreen = session->fullscreen) {
            return fullscreen.value();
        }
    }
    return false;
}

bool XdgToplevelWindow::initialMinimizeMode(const std::optional<XdgToplevelSessionData> &session) const
{
    if (isMinimized()) {
        return true;
    }
    if (session) {
        if (const auto minimized = session->minimized) {
            return minimized.value();
        }
    }
    return false;
}

QVector<VirtualDesktop *> XdgToplevelWindow::initialDesktops(const std::optional<XdgToplevelSessionData> &session) const
{
    if (session) {
        if (const auto desktopIds = session->desktops) {
            QVector<VirtualDesktop *> desktops;
            desktops.reserve(desktopIds->size());
            for (const QString &desktopId : *desktopIds) {
                if (VirtualDesktop *desktop = VirtualDesktopManager::self()->desktopForId(desktopId)) {
                    desktops.append(desktop);
                }
            }
            if (desktopIds->isEmpty() == desktops.isEmpty()) {
                return desktops;
            }
        }
    }

    // XdgToplevelWindow is first assigned to the current virtual desktop on the active output by the constructor.
    // However, the application can request that the window is fullscreened on a particular output, which may have a different
    // desktop. This caused the desktop to change on that output. This happened for Spectacle.
    // On the other hand there's also installPlasmaShellSurface(), which can reassign it to all desktops before initialize().
    if (moveResizeOutput() != output() && !desktops().isEmpty()) {
        return {VirtualDesktopManager::self()->currentDesktop(moveResizeOutput())};
    }

    return desktops();
}

QStringList XdgToplevelWindow::initialActivities(const std::optional<XdgToplevelSessionData> &session) const
{
    if (session) {
        if (const auto activities = session->activities) {
            return activities.value();
        }
    }
    return activities();
}

DecorationPolicy XdgToplevelWindow::initialDecorationPolicy(const std::optional<XdgToplevelSessionData> &session) const
{
    if (session) {
        if (const auto decorationPolicy = session->decorationPolicy) {
            return decorationPolicy.value();
        }
    }
    return decorationPolicy();
}

QString XdgToplevelWindow::initialShortcut(const std::optional<XdgToplevelSessionData> &session) const
{
    if (session) {
        if (const auto shortcut = session->shortcut) {
            return shortcut.value();
        }
    }
    return shortcut().toString();
}

bool XdgToplevelWindow::initialExcludeFromCapture(const std::optional<XdgToplevelSessionData> &session) const
{
    if (session) {
        if (const auto exclude = session->excludeFromCapture) {
            return exclude.value();
        }
    }
    return excludeFromCapture();
}

void XdgToplevelWindow::initialize()
{
    setupWindowRules();

    std::optional<XdgToplevelSessionData> sessionData;
    if (m_shellSurface->session()) {
        sessionData = XdgToplevelSessionData::parse(m_shellSurface->session()->read());
    }

    // Move or resize the window only if enforced by a window rule.
    auto position = rules()->checkPositionSafe(true).or_else([&]() {
        return initialPosition(sessionData);
    });
    if (position) {
        place(*position);
    }
    const QSizeF forcedSize = rules()->checkSize(initialSize(sessionData), true);
    if (forcedSize.isValid()) {
        resize(forcedSize);
    }

    setOpacity(rules()->checkOpacityInactive(opacity()));
    maximize(rules()->checkMaximize(initialMaximizeMode(sessionData), true));
    setFullScreen(rules()->checkFullScreen(initialFullScreenMode(sessionData), true));
    setOnActivities(rules()->checkActivity(initialActivities(sessionData), true));
    setDesktops(rules()->checkDesktops(initialDesktops(sessionData), true));
    setDesktopFileName(rules()->checkDesktopFile(desktopFileName(), true).toUtf8());
    setMinimized(rules()->checkMinimize(initialMinimizeMode(sessionData), true));
    setSkipTaskbar(rules()->checkSkipTaskbar(initialSkipTaskbar(sessionData), true));
    setSkipPager(rules()->checkSkipPager(initialSkipPager(sessionData), true));
    setSkipSwitcher(rules()->checkSkipSwitcher(initialSkipSwitcher(sessionData), true));
    setKeepAbove(rules()->checkKeepAbove(initialKeepAbove(sessionData), true));
    setKeepBelow(rules()->checkKeepBelow(initialKeepBelow(sessionData), true));
    setShortcut(rules()->checkShortcut(initialShortcut(sessionData), true));
    setDecorationPolicy(rules()->checkDecorationPolicy(initialDecorationPolicy(sessionData), true));
    setExcludeFromCapture(rules()->checkExcludeFromCapture(initialExcludeFromCapture(sessionData), true));

    workspace()->rulebook()->discardUsed(this, false); // Remove Apply Now rules.
    updateWindowRules(Rules::All);

    if (sessionData) {
        m_shellSurface->session()->sendRestored();
    }

    configureDecoration();
    scheduleConfigure();
    updateColorScheme();
    updateCapabilities();
    updateIcon();
    setupWindowManagementInterface();

    m_isInitialized = true;
}

void XdgToplevelWindow::updateMaximizeMode(MaximizeMode maximizeMode)
{
    if (m_maximizeMode == maximizeMode) {
        return;
    }
    m_maximizeMode = maximizeMode;
    updateWindowRules(Rules::MaximizeVert | Rules::MaximizeHoriz);
    Q_EMIT maximizedChanged();
}

void XdgToplevelWindow::updateFullScreenMode(bool set)
{
    if (m_isFullScreen == set) {
        return;
    }
    StackingUpdatesBlocker blocker1(workspace());
    m_isFullScreen = set;
    updateLayer();
    updateWindowRules(Rules::Fullscreen);
    Q_EMIT fullScreenChanged();
}

void XdgToplevelWindow::updateCapabilities()
{
    XdgToplevelInterface::Capabilities caps = XdgToplevelInterface::Capability::WindowMenu;

    if (isMaximizable()) {
        caps.setFlag(XdgToplevelInterface::Capability::Maximize);
    }
    if (isFullScreenable()) {
        caps.setFlag(XdgToplevelInterface::Capability::FullScreen);
    }
    if (isMinimizable()) {
        caps.setFlag(XdgToplevelInterface::Capability::Minimize);
    }

    if (m_capabilities != caps) {
        m_capabilities = caps;
        m_shellSurface->sendWmCapabilities(caps);
    }
}

void XdgToplevelWindow::updateIcon()
{
    if (!m_shellSurface->customIcon().isNull()) {
        setIcon(m_shellSurface->customIcon());
        return;
    }
    const QString waylandIconName = QStringLiteral("wayland");
    const QString dfIconName = iconFromDesktopFile();
    const QString iconName = dfIconName.isEmpty() ? waylandIconName : dfIconName;
    if (iconName == icon().name()) {
        return;
    }
    setIcon(QIcon::fromTheme(iconName));
}

QString XdgToplevelWindow::preferredColorScheme() const
{
    if (m_paletteInterface) {
        return rules()->checkDecoColor(m_paletteInterface->palette());
    }
    return rules()->checkDecoColor(QString());
}

void XdgToplevelWindow::installAppMenu(AppMenuInterface *appMenu)
{
    m_appMenuInterface = appMenu;

    auto updateMenu = [this](const AppMenuInterface::InterfaceAddress &address) {
        updateApplicationMenuServiceName(address.serviceName);
        updateApplicationMenuObjectPath(address.objectPath);
    };
    connect(m_appMenuInterface, &AppMenuInterface::addressChanged, this, updateMenu);
    updateMenu(appMenu->address());
}

Gravity XdgToplevelWindow::preferredConfigureGravity() const
{
    return Gravity::BottomRight;
}

Gravity XdgToplevelWindow::preferredSpontaneousGravity() const
{
    if (m_plasmaShellSurface && m_plasmaShellSurface->isPositionSet()) {
        return Gravity::BottomRight;
    } else {
        return Gravity::Center;
    }
}

DecorationMode XdgToplevelWindow::preferredDecorationMode() const
{
    return preferredDecorationMode(isRequestedFullScreen());
}

DecorationMode XdgToplevelWindow::preferredDecorationMode(bool requestedFullScreen) const
{
    if (!Decoration::DecorationBridge::hasPlugin()) {
        return DecorationMode::Client;
    } else if (requestedFullScreen) {
        return DecorationMode::None;
    }

    switch (m_decorationPolicy) {
    case DecorationPolicy::None:
        return DecorationMode::None;
    case DecorationPolicy::Server:
        return DecorationMode::Server;
    case DecorationPolicy::Shadow:
        if (Decoration::DecorationBridge::supportedStyles().contains(KDecoration3::Style::Shadow)) {
            return DecorationMode::Shadow;
        } else {
            return DecorationMode::Client;
        }
    case DecorationPolicy::ClientPreference:
        if (m_xdgDecoration) {
            switch (m_xdgDecoration->preferredMode()) {
            case XdgToplevelDecorationV1Interface::Mode::Undefined:
                return DecorationMode::Server;
            case XdgToplevelDecorationV1Interface::Mode::None:
                return DecorationMode::None;
            case XdgToplevelDecorationV1Interface::Mode::Client:
                return DecorationMode::Client;
            case XdgToplevelDecorationV1Interface::Mode::Server:
                return DecorationMode::Server;
            }
        }

        if (m_serverDecoration) {
            switch (m_serverDecoration->preferredMode()) {
            case ServerSideDecorationManagerInterface::Mode::None:
                return DecorationMode::None;
            case ServerSideDecorationManagerInterface::Mode::Client:
                return DecorationMode::Client;
            case ServerSideDecorationManagerInterface::Mode::Server:
                return DecorationMode::Server;
            }
        }

        break;
    }

    return DecorationMode::Client;
}

void XdgToplevelWindow::clearDecoration()
{
    if (m_nextDecoration) {
        disconnect(m_nextDecoration.get(), &KDecoration3::Decoration::nextStateChanged, this, &XdgToplevelWindow::processDecorationState);
    }

    m_nextDecoration = nullptr;
    m_nextDecorationState = nullptr;
}

void XdgToplevelWindow::configureDecoration()
{
    DecorationMode decorationMode = preferredDecorationMode();
    switch (decorationMode) {
    case DecorationMode::None:
    case DecorationMode::Client:
        clearDecoration();
        break;
    case DecorationMode::Server:
    case DecorationMode::Shadow: {
        const auto style = decorationMode == DecorationMode::Server
            ? KDecoration3::Style::Titled
            : KDecoration3::Style::Shadow;

        if (!m_nextDecoration || m_nextDecoration->style() != style) {
            clearDecoration();
            m_nextDecoration.reset(Workspace::self()->decorationBridge()->createDecoration(this, style));
            if (isDeleted()) {
                return;
            }
            if (m_nextDecoration) {
                connect(m_nextDecoration.get(), &KDecoration3::Decoration::nextStateChanged, this, &XdgToplevelWindow::processDecorationState);
                m_nextDecorationState = m_nextDecoration->nextState()->clone();
            }
        }
        if (!m_nextDecoration) {
            qCDebug(KWIN_CORE) << "Failed to create decoration for" << this << "falling back to client-side decoration";
            decorationMode = DecorationMode::Client;
        }
        break;
    }
    }

    // All decoration updates are synchronized to toplevel configure events.
    if (m_xdgDecoration) {
        configureXdgDecoration(decorationMode);
    } else if (m_serverDecoration) {
        configureServerDecoration(decorationMode);
    }
    scheduleConfigure();
}

void XdgToplevelWindow::processDecorationState(std::shared_ptr<KDecoration3::DecorationState> state)
{
    if (isDeleted() || !m_nextDecoration || (sender() && sender() != m_nextDecoration.get())) {
        return;
    }

    const auto previousState = m_nextDecorationState;
    m_nextDecorationState = state->clone();
    if (!m_shellSurface->isConfigured()) {
        return;
    }
    // Stage the configure before changing geometry: output-property callbacks can commit
    // older content, which must not synchronize over the new requested frame.
    scheduleConfigure();

    if (!previousState || m_nextDecoration.get() != decoration() || moveResizeGeometry().isEmpty()
        || isInteractiveMoveResize() || m_geometryResizePending
        || isFullScreen() || isRequestedFullScreen()
        || maximizeMode() != MaximizeRestore || requestedMaximizeMode() != MaximizeRestore
        || m_tile || m_requestedTile || m_activeTransientRequest || m_transientOwnership
        || m_requestedTransientTileGeneration || isElectricBorderMaximizing()) {
        return;
    }

    // A floating window keeps its requested client size, including an unacknowledged resize.
    // The decoration's mutable nextState already has the new borders, so use our old snapshot.
    const auto delta = m_nextDecorationState->borders() - previousState->borders();
    if (delta.isNull()) {
        return;
    }
    // A workspace cell fixes the outer frame. Let the configured client size absorb the border change.
    if (const auto controller = workspace()->transientTileController(); controller && controller->hasAutomaticWorkspaceLayout(this)) {
        return;
    }
    RectF geometry = moveResizeGeometry();
    geometry.setSize(geometry.size() + QSizeF(delta.left() + delta.right(), delta.top() + delta.bottom()));
    // Scale-dependent borders must not move the center across an output boundary and
    // feed back into another border update. Keep the existing frame policy at that edge.
    if (workspace()->outputAt(geometry.center()) != moveResizeOutput()) {
        return;
    }

    ref();
    const auto lifetime = qScopeGuard([this]() {
        unref();
    });
    setMoveResizeGeometry(geometry);
    if (!isDeleted()) {
        notifyRequestedGeometryChanged();
    }
}

void XdgToplevelWindow::configureXdgDecoration(DecorationMode decorationMode)
{
    switch (decorationMode) {
    case DecorationMode::None: // Faked as server side mode under the hood.
        m_xdgDecoration->sendConfigure(XdgToplevelDecorationV1Interface::Mode::None);
        break;
    case DecorationMode::Client:
        m_xdgDecoration->sendConfigure(XdgToplevelDecorationV1Interface::Mode::Client);
        break;
    case DecorationMode::Server:
    case DecorationMode::Shadow:
        m_xdgDecoration->sendConfigure(XdgToplevelDecorationV1Interface::Mode::Server);
        break;
    }
}

void XdgToplevelWindow::configureServerDecoration(DecorationMode decorationMode)
{
    switch (decorationMode) {
    case DecorationMode::None:
        m_serverDecoration->setMode(ServerSideDecorationManagerInterface::Mode::None);
        break;
    case DecorationMode::Client:
        m_serverDecoration->setMode(ServerSideDecorationManagerInterface::Mode::Client);
        break;
    case DecorationMode::Server:
    case DecorationMode::Shadow:
        m_serverDecoration->setMode(ServerSideDecorationManagerInterface::Mode::Server);
        break;
    }
}

void XdgToplevelWindow::installXdgDecoration(XdgToplevelDecorationV1Interface *decoration)
{
    m_xdgDecoration = decoration;

    connect(m_xdgDecoration, &XdgToplevelDecorationV1Interface::destroyed,
            this, &XdgToplevelWindow::clearDecoration);
    connect(m_xdgDecoration, &XdgToplevelDecorationV1Interface::preferredModeChanged, this, [this] {
        if (m_isInitialized) {
            configureDecoration();
        }
    });
}

void XdgToplevelWindow::installServerDecoration(ServerSideDecorationInterface *decoration)
{
    m_serverDecoration = decoration;
    if (m_isInitialized) {
        configureDecoration();
    }

    connect(m_serverDecoration, &ServerSideDecorationInterface::destroyed,
            this, &XdgToplevelWindow::clearDecoration);
    connect(m_serverDecoration, &ServerSideDecorationInterface::preferredModeChanged, this, [this]() {
        if (m_isInitialized) {
            configureDecoration();
        }
    });
}

void XdgToplevelWindow::installPalette(ServerSideDecorationPaletteInterface *palette)
{
    m_paletteInterface = palette;

    connect(m_paletteInterface, &ServerSideDecorationPaletteInterface::paletteChanged,
            this, &XdgToplevelWindow::updateColorScheme);
    connect(m_paletteInterface, &QObject::destroyed,
            this, &XdgToplevelWindow::updateColorScheme);
    updateColorScheme();
}

void XdgToplevelWindow::installXdgDialogV1(XdgDialogV1Interface *dialog)
{
    m_xdgDialog = dialog;

    connect(dialog, &XdgDialogV1Interface::modalChanged, this, &Window::setModal);
    connect(dialog, &QObject::destroyed, this, [this] {
        setModal(false);
    });
    setModal(dialog->isModal());
}

/**
 * \todo This whole plasma shell surface thing doesn't seem right. It turns xdg-toplevel into
 * something completely different! Perhaps plasmashell surfaces need to be implemented via a
 * proprietary protocol that doesn't piggyback on existing shell surface protocols. It'll lead
 * to cleaner code and will be technically correct, but I'm not sure whether this is do-able.
 */
void XdgToplevelWindow::installPlasmaShellSurface(PlasmaShellSurfaceInterface *shellSurface)
{
    m_plasmaShellSurface = shellSurface;

    auto updatePosition = [this, shellSurface] {
        if (!isInteractiveMoveResize()) {
            place(shellSurface->position());

            // Reset the gravities so the top-left corner stays locked when the window size changes.
            m_configureGravity = preferredConfigureGravity();
            m_spontaneousGravity = preferredSpontaneousGravity();
        }
    };
    auto showUnderCursor = [this] {
        // Wait for the first commit
        auto moveUnderCursor = [this] {
            if (input()->hasPointer()) {
                place(input()->globalPointer());
                moveResize(keepInArea(moveResizeGeometry(), workspace()->clientArea(PlacementArea, this, workspace()->outputAt(pos()))));
            }
        };
        connect(this, &Window::readyForPaintingChanged, this, moveUnderCursor, Qt::SingleShotConnection);
    };
    auto updateRole = [this, shellSurface] {
        WindowType type = WindowType::Unknown;
        switch (shellSurface->role()) {
        case PlasmaShellSurfaceInterface::Role::Desktop:
            type = WindowType::Desktop;
            break;
        case PlasmaShellSurfaceInterface::Role::Panel:
            type = WindowType::Dock;
            break;
        case PlasmaShellSurfaceInterface::Role::OnScreenDisplay:
            type = WindowType::OnScreenDisplay;
            break;
        case PlasmaShellSurfaceInterface::Role::Notification:
            type = WindowType::Notification;
            break;
        case PlasmaShellSurfaceInterface::Role::ToolTip:
            type = WindowType::Tooltip;
            break;
        case PlasmaShellSurfaceInterface::Role::CriticalNotification:
            type = WindowType::CriticalNotification;
            break;
        case PlasmaShellSurfaceInterface::Role::AppletPopup:
            type = WindowType::AppletPopup;
            break;
        case PlasmaShellSurfaceInterface::Role::Normal:
        default:
            type = WindowType::Normal;
            break;
        }
        if (m_windowType == type) {
            return;
        }
        m_windowType = type;
        switch (m_windowType) {
        case WindowType::Desktop:
        case WindowType::Dock:
        case WindowType::OnScreenDisplay:
        case WindowType::Notification:
        case WindowType::CriticalNotification:
        case WindowType::Tooltip:
        case WindowType::AppletPopup:
            setOnAllDesktops(true);
#if KWIN_BUILD_ACTIVITIES
            setOnAllActivities(true);
#endif
            break;
        default:
            break;
        }
    };
    connect(shellSurface, &PlasmaShellSurfaceInterface::positionChanged, this, updatePosition);
    connect(shellSurface, &PlasmaShellSurfaceInterface::openUnderCursorRequested, this, showUnderCursor);
    connect(shellSurface, &PlasmaShellSurfaceInterface::roleChanged, this, updateRole);
    connect(shellSurface, &PlasmaShellSurfaceInterface::panelTakesFocusChanged, this, [this] {
        if (m_plasmaShellSurface->panelTakesFocus()) {
            workspace()->activateWindow(this);
        }
    });
    if (shellSurface->isPositionSet()) {
        updatePosition();
    }
    if (shellSurface->wantsOpenUnderCursor()) {
        showUnderCursor();
    }
    updateRole();

    setSkipTaskbar(shellSurface->skipTaskbar());
    connect(shellSurface, &PlasmaShellSurfaceInterface::skipTaskbarChanged, this, [this] {
        setSkipTaskbar(m_plasmaShellSurface->skipTaskbar());
    });

    setSkipSwitcher(shellSurface->skipSwitcher());
    connect(shellSurface, &PlasmaShellSurfaceInterface::skipSwitcherChanged, this, [this] {
        setSkipSwitcher(m_plasmaShellSurface->skipSwitcher());
    });
}

static bool isFiniteExtent(const RectF &rect)
{
    for (qreal value : {rect.x(), rect.y(), rect.width(), rect.height()}) {
        if (!std::isfinite(value)) {
            return false;
        }
    }
    return rect.width() > 0 && rect.height() > 0;
}

static void advanceRevision(quint64 &revision)
{
    if (revision != std::numeric_limits<quint64>::max()) {
        ++revision;
    }
}

void XdgToplevelWindow::writeRequestedFullScreen(bool set)
{
    m_isRequestedFullScreen = set;
    advanceRevision(m_requestedFullScreenRevision);
    advanceRevision(m_fullScreenIntentRevision);
}

void XdgToplevelWindow::writeFullScreenRequestedOutput(LogicalOutput *output)
{
    m_fullScreenRequestedOutput = output;
    advanceRevision(m_fullScreenIntentRevision);
}

RectF XdgToplevelWindow::ownedFullScreenExitGeometry(const RectF &managed, MaximizeMode maximizeMode) const
{
    RectF geometry = managed;
    if (maximizeMode != MaximizeRestore) {
        const RectF area = workspace()->clientArea(MaximizeArea, this, moveResizeOutput());
        if (maximizeMode & MaximizeHorizontal) {
            geometry.setLeft(area.left());
            geometry.setRight(area.right());
        }
        if (maximizeMode & MaximizeVertical) {
            geometry.setTop(area.top());
            geometry.setBottom(area.bottom());
        }
    }
    return geometry;
}

bool XdgToplevelWindow::ownedFullScreenExitFeasible(const RectF &managed, MaximizeMode maximizeMode) const
{
    // Every axis that is not maximized returns to the managed extent exactly, under the decoration
    // the exit restores: the same check an owned unmaximize makes for its released axes.
    return ownedMaximizeFeasible(managed, maximizeMode, MaximizeFull);
}

std::optional<XdgToplevelWindow::OwnedFullScreen> XdgToplevelWindow::ownedFullScreenPlan(bool set) const
{
    // Only an ordinary toggle qualifies: no interactive operation, a live current ownership record,
    // and, when entering, no client-requested output other than the one the ownership lives on (a
    // different output leaves that context, so the legacy path moves and releases as before). An
    // exit must be able to return to the managed extents; the decoration it restores does not
    // exist while fullscreen, so this is exact when no server decoration will return and only a
    // necessary condition otherwise, settled exactly once the decoration is configured.
    const auto exhausted = std::numeric_limits<quint64>::max();
    if (isInteractiveMoveResize() || !m_transientOwnership || m_requestedFullScreenRevision >= exhausted - 1
        || m_fullScreenIntentRevision >= exhausted - 2) {
        return std::nullopt;
    }
    const auto generation = m_transientOwnership->generation;
    if (!transientOwnershipIsCurrent(generation)) {
        return std::nullopt;
    }
    const RectF managed = transientTileFrame(m_transientOwnership->tile->windowGeometry(), true);
    if (!isFiniteExtent(managed)) {
        return std::nullopt;
    }
    const MaximizeMode maximizeMode = m_requestedMaximizeMode;
    if (set) {
        if (m_fullScreenRequestedOutput && m_fullScreenRequestedOutput.data() != moveResizeOutput()) {
            return std::nullopt;
        }
    } else {
        if (!ownedFullScreenExitFeasible(managed, maximizeMode)) {
            return std::nullopt;
        }
        if (preferredDecorationMode(false) == DecorationMode::Server && !m_nextDecoration) {
            // A returning server decoration raises the enforced client minimum to 150 on each
            // returning axis; the frame cannot be smaller than that client.
            const qreal enforcedMinimum = 150;
            if ((!(maximizeMode & MaximizeHorizontal) && managed.width() < enforcedMinimum)
                || (!(maximizeMode & MaximizeVertical) && managed.height() < enforcedMinimum)) {
                return std::nullopt;
            }
        }
    }
    return OwnedFullScreen{generation, managed, ownedFullScreenExitGeometry(managed, maximizeMode), maximizeMode, m_requestedMaximizeRevision,
                           m_fullScreenRequestedOutput, !m_fullScreenRequestedOutput.isNull(), m_minimumSize, m_maximumSize};
}

XdgToplevelWindow::OwnedFullScreenOutcome XdgToplevelWindow::setFullScreenOwned(const OwnedFullScreen &plan, bool set)
{
    ref();
    const auto lifetime = qScopeGuard([this]() {
        unref();
    });
    const auto before = makeTileAssignmentFence();
    writeRequestedFullScreen(set);
    const auto revision = m_requestedFullScreenRevision;
    bool legacy = false;
    // Publishing the requested state to the client is this write's own obligation: it is discharged
    // as long as the write is still current, whatever happened to the geometry, and reports no
    // success. Only an exit the legacy path takes over below, before anything owned has happened,
    // publishes through that path instead.
    const auto publish = qScopeGuard([this, revision, &legacy]() {
        if (!legacy && !isDeleted() && m_requestedFullScreenRevision == revision) {
            doSetFullScreen();
        }
    });
    QPointer<LogicalOutput> requestedOutput = plan.requestedOutput;
    bool hadRequestedOutput = plan.hadRequestedOutput;
    quint64 intentRevision = m_fullScreenIntentRevision;
    const auto intentCurrent = [&]() {
        return m_fullScreenIntentRevision == intentRevision && m_requestedMaximizeRevision == plan.maximizeRevision
            && (hadRequestedOutput ? (!requestedOutput.isNull() && m_fullScreenRequestedOutput.data() == requestedOutput.data())
                                   : m_fullScreenRequestedOutput.isNull());
    };
    const auto current = [&]() {
        return !isDeleted() && before.isCurrentFor(*this) && transientOwnershipIsCurrent(plan.generation) && intentCurrent();
    };
    // The decoration is configured through plugin code: a callback boundary of its own. A handler
    // that revoked ownership, changed fenced state, wrote the fullscreen or maximize intent (even
    // back to the same value) or changed the requested output holds the newer intent: nothing but
    // the state write happened, and only that is published.
    // An exit to an unmaximized or horizontally maximized tile whose server decoration returns now:
    // the plan fitted the tile without that decoration, which does not exist while fullscreen.
    // What deciding between the plan's rectangle and the owned target needs is captured before the
    // decoration's callbacks.
    struct ReturnBasis
    {
        RectF target;
        RectF cell;
        qreal scale;
        qreal clientScale;
        QPointer<LogicalOutput> output;
    };
    std::optional<ReturnBasis> returning;
    if (!set && (plan.maximizeMode == MaximizeRestore || plan.maximizeMode == MaximizeHorizontal) && !m_nextDecoration && surface()
        && transientOwnershipIsCurrent(plan.generation)) {
        returning = ReturnBasis{m_transientOwnership->target, m_transientOwnership->tile->windowGeometry(), nextTargetScale(),
                                surface()->serverScale() * surface()->compositorToClientScale(), moveResizeOutput()};
    }
    configureDecoration();
    if (!current()) {
        return OwnedFullScreenOutcome::Stopped;
    }
    if (!set) {
        // The restored decoration's borders and enforced minimum are known only now, so the exit's
        // dispatch is validated here, after a prefix (the state write and the decoration
        // configuration) the legacy path shares. If the managed extents cannot be returned to under
        // that decoration while the client's own size hints are those of the plan, that is the
        // exit's predictable effect: the legacy exit takes the operation over and releases as
        // before. Changed hints are a handler's newer intent and end the operation here. The hint
        // comparison is deliberately narrow: rule limits and the decoration's state are separate
        // inputs the exact check already reflects.
        if (!ownedFullScreenExitFeasible(plan.managed, plan.maximizeMode)) {
            legacy = m_minimumSize == plan.minimumHint && m_maximumSize == plan.maximumHint;
            return legacy ? OwnedFullScreenOutcome::Legacy : OwnedFullScreenOutcome::Stopped;
        }
        writeFullScreenRequestedOutput(nullptr);
        requestedOutput.clear();
        hadRequestedOutput = false;
        intentRevision = m_fullScreenIntentRevision;
    }
    // The exit returns to the owned target, not the plan's rectangle, when the returning server
    // decoration makes that target the fit of the same tile again, on the same output and scales.
    // A horizontal maximize keeps the plan's work-area edges and takes only the recorded top and
    // bottom. The decoration is then sealed: the object, its borders as the plugin states them
    // (which the request is dispatched under) and as they will be configured.
    // That mode decides on the released height alone, as the plan does: the client's width limits
    // constrain neither the work area's width nor, here, the owned one. Every step of the frame
    // round trip (isTransientRestoreFrameFeasible) is per axis, so its height is checked by itself.
    const auto heightReturns = [this](const RectF &frame) {
        if (isDeleted() || !surface() || !std::isfinite(frame.width()) || !std::isfinite(frame.height()) || frame.width() <= 0 || frame.height() <= 0) {
            return false;
        }
        const qreal scale = nextTargetScale();
        if (!std::isfinite(scale) || scale <= 0) {
            return false;
        }
        const QSizeF client = surface()->snappedSize(requestedDeviceClientSize(frame.size(), scale));
        if (!std::isfinite(client.height()) || client.height() <= 0) {
            return false;
        }
        if (constrainClientSize(client).height() != client.height()) {
            return false;
        }
        return samePixels(nextClientSizeToFrameSize(snapToPixels(client, scale)).height(), frame.height(), scale);
    };
    struct SealedDecoration
    {
        QPointer<KDecoration3::Decoration> decoration;
        QMarginsF next;
        QMarginsF wire;
        RectF cell;
        qreal scale;
        RectF recorded;
        bool horizontal;
    };
    std::optional<SealedDecoration> sealed;
    RectF target = plan.target;
    if (returning) {
        const RectF recorded = returning->target;
        const bool horizontal = plan.maximizeMode == MaximizeHorizontal;
        RectF projected = recorded;
        if (horizontal) {
            projected = plan.target;
            projected.setTop(recorded.top());
            projected.setBottom(recorded.bottom());
        }
        if (returning->output && m_nextDecoration && m_nextDecoration->style() == KDecoration3::Style::Titled && m_nextDecorationState
            && projected != plan.target) {
            LogicalOutput *output = returning->output.data();
            const QMarginsF next = m_nextDecoration->nextState()->borders();
            const QMarginsF wire = m_nextDecorationState->borders();
            // The released height is the one the tile's height fits to under these borders
            // (transientTileFrame's axis), and the frame's own height round trip holds.
            const auto heightFits = [&]() {
                const qreal height = returning->cell.height();
                const auto fit = bordersOnPixelGrid(next.top(), next.bottom(), returning->scale)
                    ? fitLegacyTransientAxis(height, next.top(), next.bottom(), returning->scale, returning->clientScale)
                    : fitClientGridTransientAxis(height, next.top(), next.bottom(), returning->scale, returning->clientScale);
                return fit && samePixels(recorded.y(), returning->cell.y(), returning->scale) && samePixels(*fit, recorded.height(), returning->scale)
                    && heightReturns(recorded);
            };
            if (m_transientOwnership->target == recorded && m_transientOwnership->tile->windowGeometry() == returning->cell
                && moveResizeOutput() == output && nextTargetScale() == returning->scale && output->scale() == returning->scale
                && surface()->serverScale() * surface()->compositorToClientScale() == returning->clientScale && next == wire
                && (horizontal ? heightFits()
                               : samePixels(transientTileFrame(returning->cell, true), recorded, returning->scale) && isTransientClientRestoreFrameFeasible(recorded))
                && workspace()->outputAt(projected.center()) == output) {
                target = projected;
                sealed = SealedDecoration{m_nextDecoration.get(), next, wire, returning->cell, returning->scale, recorded, horizontal};
            }
        }
    }
    // Neither the fence nor the ownership record sees the fullscreen, output or maximize intent or
    // the client's size limits, so the owned writes carry them as their own constraint for every
    // child boundary; captured by value, the constraint outlives nothing of this frame. A sealed
    // decoration, cell and scale are part of it, and so is the recorded owned frame's own
    // feasibility (only its height under a horizontal maximize; never that of a maximized axis).
    const auto constraint = [this, managed = plan.managed, maximizeMode = plan.maximizeMode, maximizeRevision = plan.maximizeRevision,
                             intentRevision, hadRequestedOutput, requestedOutput, set, sealed, heightReturns]() {
        return m_fullScreenIntentRevision == intentRevision && m_requestedMaximizeRevision == maximizeRevision
            && (hadRequestedOutput ? (!requestedOutput.isNull() && m_fullScreenRequestedOutput.data() == requestedOutput.data())
                                   : m_fullScreenRequestedOutput.isNull())
            && (set || ownedFullScreenExitFeasible(managed, maximizeMode))
            && (!sealed
                || (sealed->decoration && m_nextDecoration.get() == sealed->decoration.data() && m_nextDecoration->nextState()->borders() == sealed->next
                    && m_nextDecorationState && m_nextDecorationState->borders() == sealed->wire && m_transientOwnership && m_transientOwnership->tile
                    && m_transientOwnership->tile->windowGeometry() == sealed->cell && nextTargetScale() == sealed->scale
                    && (sealed->horizontal ? heightReturns(sealed->recorded) : isTransientClientRestoreFrameFeasible(sealed->recorded))));
    };
    const auto configured = makeTileAssignmentFence();
    if (set) {
        // Legacy consumers (the placement tracker, a legacy exit after a release) read the restore
        // field: it holds the rectangle an owned exit returns to. The write is a callback boundary;
        // a handler's replacement stands and ends the operation.
        const auto restore = setFullscreenGeometryRestoreForAssignment(plan.target, configured, OwnedProvenance::forOwnership(plan.generation, constraint));
        if (restore.outcome != AssignmentStepOutcome::AppliedCurrent || !assignmentResultIsCurrent(restore)) {
            return OwnedFullScreenOutcome::Stopped;
        }
        // The ownership pins the move-resize output to the recorded one, and a requested output
        // was admitted only when it is that same output.
        const RectF area = workspace()->clientArea(FullScreenArea, this, moveResizeOutput());
        const auto request = requestMoveResizeForOwnership(area, MoveResizeMode::MoveResize, *restore.checkpoint, plan.generation, constraint);
        if (request.result.outcome != AssignmentStepOutcome::AppliedCurrent || !assignmentResultIsCurrent(request.result)) {
            return OwnedFullScreenOutcome::Stopped;
        }
    } else {
        // The restore field is left as it is, as on the legacy exit; the geometry returns to the
        // rectangle chosen above, never to that field.
        const auto request = requestMoveResizeForOwnership(target, MoveResizeMode::MoveResize, configured, plan.generation, constraint);
        if (request.result.outcome != AssignmentStepOutcome::AppliedCurrent || !assignmentResultIsCurrent(request.result)) {
            return OwnedFullScreenOutcome::Stopped;
        }
    }
    markAsPlaced();
    return OwnedFullScreenOutcome::Applied;
}

void XdgToplevelWindow::setFullScreen(bool set)
{
    set = rules()->checkFullScreen(set);
    if (set && !isFullScreenable()) {
        return;
    }

    if (m_isRequestedFullScreen == set) {
        return;
    }

    applyFullScreen(set);
}

XdgToplevelWindow::OwnedFullScreenOutcome XdgToplevelWindow::applyFullScreen(bool set)
{
    if (isDeleted()) {
        return OwnedFullScreenOutcome::Stopped;
    }
    ref();
    const auto lifetime = qScopeGuard([this]() {
        unref();
    });
    // An owner keeps its placement authority through an ordinary toggle. Eligibility is decided
    // before the first callback; only an exit's exact feasibility may still be open then, because
    // the decoration it restores does not exist while fullscreen. That dispatch is validated right
    // after the decoration is configured, a prefix both paths share; a superseded owned operation
    // never reaches the legacy tail.
    if (const auto plan = ownedFullScreenPlan(set)) {
        const auto outcome = setFullScreenOwned(*plan, set);
        if (outcome != OwnedFullScreenOutcome::Legacy) {
            return outcome;
        }
    } else {
        writeRequestedFullScreen(set);
        configureDecoration();
    }
    if (isDeleted()) {
        return OwnedFullScreenOutcome::Legacy;
    }
    finishFullScreenLegacy(set);
    return OwnedFullScreenOutcome::Legacy;
}

void XdgToplevelWindow::finishFullScreenLegacy(bool set)
{
    if (isDeleted()) {
        return;
    }
    ref();
    const auto lifetime = qScopeGuard([this]() {
        unref();
    });
    if (set) {
        const QPointer<LogicalOutput> output = m_fullScreenRequestedOutput ? m_fullScreenRequestedOutput.data() : moveResizeOutput();
        setFullscreenGeometryRestore(moveResizeGeometry());
        if (isDeleted()) {
            return;
        }
        const LogicalOutput *targetOutput = output ? output.data() : moveResizeOutput();
        moveResize(workspace()->clientArea(FullScreenArea, this, targetOutput));
    } else {
        writeFullScreenRequestedOutput(nullptr);
        if (fullscreenGeometryRestore().isValid()) {
            moveResize(RectF(fullscreenGeometryRestore().topLeft(),
                             constrainFrameSize(fullscreenGeometryRestore().size())));
        } else {
            // this can happen when the window was first shown already fullscreen,
            // so let the client set the size by itself
            moveResize(RectF(workspace()->clientArea(PlacementArea, this).topLeft(), QSize(0, 0)));
        }
    }
    if (isDeleted()) {
        return;
    }

    markAsPlaced();

    doSetFullScreen();
}

void XdgToplevelWindow::maximize(MaximizeMode mode, const RectF &restore)
{
    if (changeMaximizeRecursion || isDeleted()) {
        return;
    }

    if (!isResizable() || isAppletPopup()) {
        return;
    }

    ref();
    const auto lifetime = qScopeGuard([this]() {
        unref();
    });

    const RectF clientArea = isElectricBorderMaximizing() ? workspace()->clientArea(MaximizeArea, this, interactiveMoveResizeAnchor()) : workspace()->clientArea(MaximizeArea, this, moveResizeOutput());

    const MaximizeMode oldMode = m_requestedMaximizeMode;
    const RectF oldGeometry = moveResizeGeometry();

    mode = rules()->checkMaximize(mode);
    if (m_requestedMaximizeMode == mode) {
        return;
    }

    // An owner keeps its placement authority through an ordinary toggle. The choice is made before
    // the first callback; afterwards only that operation's own checks decide, never this path.
    if (const auto plan = ownedMaximizePlan(mode, oldMode, restore)) {
        maximizeOwned(*plan, mode, oldMode, oldGeometry, clientArea);
        return;
    }

    Q_EMIT maximizedAboutToChange(mode);
    if (isDeleted()) {
        return;
    }
    writeRequestedMaximizeMode(mode);

    // call into decoration update borders
    if (m_nextDecoration && !(options->borderlessMaximizedWindows() && m_requestedMaximizeMode == MaximizeFull)) {
        changeMaximizeRecursion = true;
        const auto resetRecursion = qScopeGuard([]() {
            changeMaximizeRecursion = false;
        });
        const QPointer<KDecoration3::DecoratedWindow> c(m_nextDecoration->window());
        if (c && (m_requestedMaximizeMode & MaximizeVertical) != (oldMode & MaximizeVertical)) {
            Q_EMIT c->maximizedVerticallyChanged(m_requestedMaximizeMode & MaximizeVertical);
        }
        if (!isDeleted() && c && m_nextDecoration && m_nextDecoration->window() == c.data()
            && (m_requestedMaximizeMode & MaximizeHorizontal) != (oldMode & MaximizeHorizontal)) {
            Q_EMIT c->maximizedHorizontallyChanged(m_requestedMaximizeMode & MaximizeHorizontal);
        }
        if (!isDeleted() && c && m_nextDecoration && m_nextDecoration->window() == c.data()
            && (m_requestedMaximizeMode == MaximizeFull) != (oldMode == MaximizeFull)) {
            Q_EMIT c->maximizedChanged(m_requestedMaximizeMode == MaximizeFull);
        }
    }
    if (isDeleted()) {
        return;
    }

    if (options->borderlessMaximizedWindows()) {
        setNoBorder(m_requestedMaximizeMode == MaximizeFull);
        if (isDeleted()) {
            return;
        }
    }

    if (!restore.isNull()) {
        setGeometryRestore(restore);
    } else {
        if (requestedQuickTileMode() == QuickTileMode(QuickTileFlag::None)) {
            RectF savedGeometry = geometryRestore();
            if (!(oldMode & MaximizeVertical)) {
                savedGeometry.setTop(oldGeometry.top());
                savedGeometry.setBottom(oldGeometry.bottom());
            }
            if (!(oldMode & MaximizeHorizontal)) {
                savedGeometry.setLeft(oldGeometry.left());
                savedGeometry.setRight(oldGeometry.right());
            }
            setGeometryRestore(savedGeometry);
        }
    }
    if (isDeleted()) {
        return;
    }

    if (m_requestedMaximizeMode != MaximizeRestore) {
        exitQuickTileMode();
        if (isDeleted()) {
            return;
        }
    }

    RectF geometry = oldGeometry;

    if (m_requestedMaximizeMode & MaximizeHorizontal) {
        // Stretch the window vertically to fit the size of the maximize area.
        geometry.setLeft(clientArea.left());
        geometry.setRight(clientArea.right());
    } else if (oldMode & MaximizeHorizontal) {
        if (geometryRestore().isValid()) {
            // The window is no longer maximized horizontally and the saved geometry is valid.
            geometry.setWidth(std::max(geometryRestore().width(), minSize().width()));
            geometry.moveHorizontalCenter(geometryRestore().horizontalCenter());
        } else {
            // The window is no longer maximized horizontally and the saved geometry is
            // invalid. This would happen if the window had been mapped in the maximized state.
            // We ask the client to resize the window horizontally to its preferred size.
            geometry.setX(clientArea.x());
            geometry.setWidth(0);
        }
    }

    if (m_requestedMaximizeMode & MaximizeVertical) {
        // Stretch the window horizontally to fit the size of the maximize area.
        geometry.setTop(clientArea.top());
        geometry.setBottom(clientArea.bottom());
    } else if (oldMode & MaximizeVertical) {
        if (geometryRestore().isValid()) {
            // The window is no longer maximized vertically and the saved geometry is valid.
            geometry.setHeight(std::max(geometryRestore().height(), minSize().height()));
            geometry.moveVerticalCenter(geometryRestore().verticalCenter());
        } else {
            // The window is no longer maximized vertically and the saved geometry is
            // invalid. This would happen if the window had been mapped in the maximized state.
            // We ask the client to resize the window vertically to its preferred size.
            geometry.setY(clientArea.y());
            geometry.setHeight(0);
        }
    }

    moveResize(geometry);
    if (isDeleted()) {
        return;
    }
    markAsPlaced();

    doSetMaximized();
}

void XdgToplevelWindow::writeRequestedMaximizeMode(MaximizeMode mode)
{
    m_requestedMaximizeMode = mode;
    if (m_requestedMaximizeRevision != std::numeric_limits<quint64>::max()) {
        ++m_requestedMaximizeRevision;
    }
}

bool XdgToplevelWindow::ownedMaximizeFeasible(const RectF &managed, MaximizeMode mode, MaximizeMode oldMode) const
{
    if (isDeleted() || !surface() || !isFiniteExtent(managed)) {
        return false;
    }
    // A released axis returns to the managed extent exactly, so the client's size limits must
    // allow that extent; an owner is never silently enlarged or recentred.
    const MaximizeMode released = MaximizeMode(oldMode & ~mode);
    if (released == MaximizeRestore) {
        return true;
    }
    const qreal scale = nextTargetScale();
    if (!std::isfinite(scale) || scale <= 0) {
        return false;
    }
    // Compared on the output's pixels: the constrained size is put together from a client size
    // and its borders, the managed one is read back from a rectangle (samePixels). Under
    // fractional scaling, a managed frame sitting at minSize or maxSize can commit slightly
    // outside [minSize, maxSize] in logical pixels; accept it when the configure-snapped client
    // size satisfies size hints and round-trips to the managed axis.
    const QSizeF constrained = constrainFrameSize(managed.size());
    const QSizeF client = surface()->snappedSize(requestedDeviceClientSize(managed.size(), scale));
    const bool clientValid = std::isfinite(client.width()) && std::isfinite(client.height()) && client.width() > 0 && client.height() > 0;
    const QSizeF constrainedClient = clientValid ? constrainClientSize(client) : QSizeF();
    const QSizeF roundTrip = clientValid ? nextClientSizeToFrameSize(snapToPixels(client, scale)) : QSizeF();
    const bool widthOk = !(released & MaximizeHorizontal)
        || samePixels(constrained.width(), managed.width(), scale)
        || (clientValid && constrainedClient.width() == client.width() && samePixels(roundTrip.width(), managed.width(), scale));
    const bool heightOk = !(released & MaximizeVertical)
        || samePixels(constrained.height(), managed.height(), scale)
        || (clientValid && constrainedClient.height() == client.height() && samePixels(roundTrip.height(), managed.height(), scale));
    return widthOk && heightOk;
}

std::optional<XdgToplevelWindow::OwnedMaximize> XdgToplevelWindow::ownedMaximizePlan(MaximizeMode mode, MaximizeMode oldMode, const RectF &restore) const
{
    // Only an ordinary toggle qualifies: no caller-supplied restore rectangle, no interactive or
    // electric-border operation, and a live current ownership record whose managed rectangle the
    // released axes can actually return to. Anything else, including a record whose tile or context
    // is no longer usable, takes the legacy path and releases as before; the recorded adoption
    // rectangle is never a substitute for current placement authority.
    if (!restore.isNull() || isInteractiveMoveResize() || isElectricBorderMaximizing() || !m_transientOwnership
        || m_requestedMaximizeRevision >= std::numeric_limits<quint64>::max() - 1) {
        return std::nullopt;
    }
    const auto generation = m_transientOwnership->generation;
    if (!transientOwnershipIsCurrent(generation)) {
        return std::nullopt;
    }
    const RectF managed = transientTileFrame(m_transientOwnership->tile->windowGeometry(), true);
    if (!ownedMaximizeFeasible(managed, mode, oldMode)) {
        return std::nullopt;
    }
    return OwnedMaximize{generation, managed};
}

void XdgToplevelWindow::maximizeOwned(const OwnedMaximize &plan, MaximizeMode mode, MaximizeMode oldMode, const RectF &oldGeometry, const RectF &clientArea)
{
    ref();
    const auto lifetime = qScopeGuard([this]() {
        unref();
    });
    const auto before = makeTileAssignmentFence();
    const auto revisionBefore = m_requestedMaximizeRevision;
    Q_EMIT maximizedAboutToChange(mode);
    // A handler that revoked ownership, changed fenced state, wrote the requested mode (even back
    // to the same value) or changed the client's size limits holds the newer intent. Nothing was
    // written, so nothing is published.
    if (isDeleted() || !before.isCurrentFor(*this) || m_requestedMaximizeRevision != revisionBefore
        || !transientOwnershipIsCurrent(plan.generation) || !ownedMaximizeFeasible(plan.managed, mode, oldMode)) {
        return;
    }
    writeRequestedMaximizeMode(mode);
    const auto revision = m_requestedMaximizeRevision;
    // Publishing the requested mode to the client is this write's own obligation: it is discharged
    // as long as the write is still current, whatever happened to the geometry, and reports no success.
    const auto publish = qScopeGuard([this, revision]() {
        if (!isDeleted() && m_requestedMaximizeRevision == revision) {
            doSetMaximized();
        }
    });
    const auto written = makeTileAssignmentFence();
    const auto current = [&]() {
        return !isDeleted() && m_requestedMaximizeRevision == revision && written.isCurrentFor(*this)
            && transientOwnershipIsCurrent(plan.generation) && ownedMaximizeFeasible(plan.managed, mode, oldMode);
    };
    if (m_nextDecoration && !(options->borderlessMaximizedWindows() && mode == MaximizeFull)) {
        // Every signal is a callback boundary of its own, and a handler may replace the decoration.
        const QPointer<KDecoration3::DecoratedWindow> decorated(m_nextDecoration->window());
        changeMaximizeRecursion = true;
        const auto recursion = qScopeGuard([this]() {
            changeMaximizeRecursion = false;
        });
        const auto decorationCurrent = [&]() {
            return current() && decorated && m_nextDecoration && m_nextDecoration->window() == decorated.data();
        };
        if ((mode & MaximizeVertical) != (oldMode & MaximizeVertical)) {
            Q_EMIT decorated->maximizedVerticallyChanged(mode & MaximizeVertical);
            if (!decorationCurrent()) {
                return;
            }
        }
        if ((mode & MaximizeHorizontal) != (oldMode & MaximizeHorizontal)) {
            Q_EMIT decorated->maximizedHorizontallyChanged(mode & MaximizeHorizontal);
            if (!decorationCurrent()) {
                return;
            }
        }
        if ((mode == MaximizeFull) != (oldMode == MaximizeFull)) {
            Q_EMIT decorated->maximizedChanged(mode == MaximizeFull);
            if (!decorationCurrent()) {
                return;
            }
        }
    }
    if (options->borderlessMaximizedWindows()) {
        setNoBorder(mode == MaximizeFull);
        if (!current()) {
            return;
        }
    }
    // The restore field keeps floating A and the association stays. Maximized axes span the area;
    // released axes return to the managed rectangle frozen before the first callback.
    RectF geometry = oldGeometry;
    if (mode & MaximizeHorizontal) {
        geometry.setLeft(clientArea.left());
        geometry.setRight(clientArea.right());
    } else if (oldMode & MaximizeHorizontal) {
        geometry.setLeft(plan.managed.left());
        geometry.setRight(plan.managed.right());
    }
    if (mode & MaximizeVertical) {
        geometry.setTop(clientArea.top());
        geometry.setBottom(clientArea.bottom());
    } else if (oldMode & MaximizeVertical) {
        geometry.setTop(plan.managed.top());
        geometry.setBottom(plan.managed.bottom());
    }
    // The client's size limits are visible to neither the fence nor the ownership record, so the
    // request carries this operation's feasibility as its own constraint for every child boundary.
    const auto request = requestMoveResizeForOwnership(geometry, MoveResizeMode::MoveResize, written, plan.generation, [this, &plan, mode, oldMode]() {
        return ownedMaximizeFeasible(plan.managed, mode, oldMode);
    });
    // The request allocated a newer generation, so its own result, not the earlier fence, says
    // whether this operation is still the current one.
    if (request.result.outcome != AssignmentStepOutcome::AppliedCurrent || !assignmentResultIsCurrent(request.result)
        || m_requestedMaximizeRevision != revision) {
        return;
    }
    markAsPlaced();
}

bool XdgToplevelWindow::canNormalizeMaximizeForAssignment() const
{
    // This is an ordinary normalization: an owner or an active request keeps its own path (an
    // ingress revokes at its public cancellation boundary first), a rule or a running operation
    // keeps the mode, the decoration's recursion guard is honoured, and the whole step must have
    // headroom before anything is written: the restore capture takes one placement continuation
    // increment and the guarded request reserves its synchronization writes plus one committed
    // change, so a shortage known at entry refuses rather than superseding after the mode write.
    const auto exhausted = std::numeric_limits<quint64>::max();
    return !(changeMaximizeRecursion || m_transientOwnership || m_activeTransientRequest || !isResizable() || isAppletPopup()
             || isInteractiveMoveResize() || isElectricBorderMaximizing() || rules()->checkMaximize(MaximizeRestore) != MaximizeRestore
             || !supportsAssignmentGeometryRequest() || m_requestedMaximizeRevision >= exhausted - 1
             || m_placementContinuationRevision >= exhausted - assignmentPlacementBudget || m_geometryRequestGeneration >= exhausted - 1
             || m_geometryUpdateGeneration >= exhausted - 1);
}

Window::AssignmentStepResult XdgToplevelWindow::normalizeMaximizeForAssignment(const TileAssignmentFence &before, OwnedProvenance owned)
{
    ref();
    const auto lifetime = qScopeGuard([this]() {
        unref();
    });
    AssignmentStepResult result;
    if (!before.isCurrentFor(*this) || !ownedProvenanceIsCurrent(owned)) {
        result.outcome = AssignmentStepOutcome::Superseded;
        return result;
    }
    // Mutation-free refusals, the same predicate an ingress preflights before any of its own
    // mutations.
    if (!canNormalizeMaximizeForAssignment()) {
        return result;
    }
    // The size limits frozen before the first callback: the effective ones, which every boundary
    // up to the operation's own decoration transition must find unchanged, and the client's
    // rule-checked ones, which that transition itself does not touch. The receipt pins the
    // effective limits the geometry is computed under; its constraint is chained onto the incoming
    // provenance and captured by value.
    const QSizeF entryMinimum = minSize();
    const QSizeF entryMaximum = maxSize();
    const QSizeF clientMinimum = ruleCheckedMinimumSize();
    const QSizeF clientMaximum = ruleCheckedMaximumSize();
    const auto entryLimitsHold = [&]() {
        return minSize() == entryMinimum && maxSize() == entryMaximum;
    };
    const auto receiptFor = [this, owned](quint64 revision, const QSizeF &minimum, const QSizeF &maximum) {
        return owned.withConstraint([this, revision, minimum, maximum]() {
            return !isDeleted() && m_requestedMaximizeRevision == revision && minSize() == minimum && maxSize() == maximum;
        });
    };
    const MaximizeMode oldMode = m_requestedMaximizeMode;
    if (oldMode == MaximizeRestore) {
        // An operation-owned no-op: nothing recorded, a fresh checkpoint, the receipt still detects
        // a later requested-mode change.
        result.owned = receiptFor(m_requestedMaximizeRevision, entryMinimum, entryMaximum);
        result.checkpoint = makeTileAssignmentCheckpoint();
        result.outcome = assignmentResultIsCurrent(result) ? AssignmentStepOutcome::AppliedCurrent : AssignmentStepOutcome::Superseded;
        if (result.outcome != AssignmentStepOutcome::AppliedCurrent) {
            result.checkpoint.reset();
        }
        return result;
    }
    // The validated entry state as an owned snapshot: the caller's fence is borrowed and a handler
    // may destroy it, so it is never read again after the first callback. The other inputs are
    // frozen as the legacy path reads them.
    const TileAssignmentFence entry = makeTileAssignmentFence();
    const RectF oldGeometry = moveResizeGeometry();
    const RectF clientArea = workspace()->clientArea(MaximizeArea, this, moveResizeOutput());
    const auto revisionBefore = m_requestedMaximizeRevision;
    Q_EMIT maximizedAboutToChange(MaximizeRestore);
    if (isDeleted() || !entry.isCurrentFor(*this) || !ownedProvenanceIsCurrent(owned) || m_requestedMaximizeRevision != revisionBefore || !entryLimitsHold()) {
        result.outcome = AssignmentStepOutcome::Superseded;
        return result;
    }
    writeRequestedMaximizeMode(MaximizeRestore);
    const auto revision = m_requestedMaximizeRevision;
    // From here every stop is a supersession: the mode is written and its publication is this
    // write's own obligation, discharged while the write is current.
    result.outcome = AssignmentStepOutcome::Superseded;
    const auto publish = qScopeGuard([this, revision]() {
        if (!isDeleted() && m_requestedMaximizeRevision == revision) {
            doSetMaximized();
        }
    });
    const auto written = makeTileAssignmentFence();
    const auto current = [&]() {
        return !isDeleted() && written.isCurrentFor(*this) && ownedProvenanceIsCurrent(owned) && m_requestedMaximizeRevision == revision && entryLimitsHold();
    };
    if (m_nextDecoration) {
        // Every signal is a callback boundary of its own, and a handler may replace the decoration.
        const QPointer<KDecoration3::DecoratedWindow> decorated(m_nextDecoration->window());
        changeMaximizeRecursion = true;
        const auto recursion = qScopeGuard([this]() {
            changeMaximizeRecursion = false;
        });
        const auto decorationCurrent = [&]() {
            return current() && decorated && m_nextDecoration && m_nextDecoration->window() == decorated.data();
        };
        if (oldMode & MaximizeVertical) {
            Q_EMIT decorated->maximizedVerticallyChanged(false);
            if (!decorationCurrent()) {
                return result;
            }
        }
        if (oldMode & MaximizeHorizontal) {
            Q_EMIT decorated->maximizedHorizontallyChanged(false);
            if (!decorationCurrent()) {
                return result;
            }
        }
        if (oldMode == MaximizeFull) {
            Q_EMIT decorated->maximizedChanged(false);
            if (!decorationCurrent()) {
                return result;
            }
        }
    }
    QSizeF minimum = entryMinimum;
    QSizeF maximum = entryMaximum;
    if (options->borderlessMaximizedWindows()) {
        // The operation's own decoration transition changes the enforced minimum, so the receipt
        // is established against the limits after it. What must not change across it: the policy
        // this operation set, the client's rule-checked limits, and the fenced state.
        setNoBorder(false);
        if (isDeleted() || !written.isCurrentFor(*this) || !ownedProvenanceIsCurrent(owned) || m_requestedMaximizeRevision != revision
            || decorationPolicy() != rules()->checkDecorationPolicy(DecorationPolicy::ClientPreference)
            || ruleCheckedMinimumSize() != clientMinimum || ruleCheckedMaximumSize() != clientMaximum) {
            return result;
        }
        minimum = minSize();
        maximum = maxSize();
    }
    const OwnedProvenance receipt = receiptFor(revision, minimum, maximum);
    // The legacy restore capture, exactly: only the axes that were not maximized are refreshed
    // from the old geometry, and nothing is captured while a quick tile is already requested.
    std::unique_ptr<TileAssignmentFence> afterRestore;
    if (requestedQuickTileMode() == QuickTileMode(QuickTileFlag::None)) {
        RectF savedGeometry = geometryRestore();
        if (!(oldMode & MaximizeVertical)) {
            savedGeometry.setTop(oldGeometry.top());
            savedGeometry.setBottom(oldGeometry.bottom());
        }
        if (!(oldMode & MaximizeHorizontal)) {
            savedGeometry.setLeft(oldGeometry.left());
            savedGeometry.setRight(oldGeometry.right());
        }
        auto restore = setGeometryRestoreForAssignment(savedGeometry, written, receipt);
        if (restore.outcome != AssignmentStepOutcome::AppliedCurrent || !assignmentResultIsCurrent(restore)) {
            return result;
        }
        afterRestore = std::move(restore.checkpoint);
    }
    const TileAssignmentFence &checkpoint = afterRestore ? *afterRestore : written;
    // The legacy geometry: a valid restore is returned to, clamped to the minimum and centred per
    // axis; an invalid one lets the client choose its size from the maximize area's origin.
    RectF geometry = oldGeometry;
    if (oldMode & MaximizeHorizontal) {
        if (geometryRestore().isValid()) {
            geometry.setWidth(std::max(geometryRestore().width(), minimum.width()));
            geometry.moveHorizontalCenter(geometryRestore().horizontalCenter());
        } else {
            geometry.setX(clientArea.x());
            geometry.setWidth(0);
        }
    }
    if (oldMode & MaximizeVertical) {
        if (geometryRestore().isValid()) {
            geometry.setHeight(std::max(geometryRestore().height(), minimum.height()));
            geometry.moveVerticalCenter(geometryRestore().verticalCenter());
        } else {
            geometry.setY(clientArea.y());
            geometry.setHeight(0);
        }
    }
    auto request = requestMoveResizeGuarded(geometry, MoveResizeMode::MoveResize, checkpoint, receipt);
    if (request.result.outcome != AssignmentStepOutcome::AppliedCurrent || !assignmentResultIsCurrent(request.result)) {
        return result;
    }
    markAsPlaced();
    // AppliedCurrent is this synchronous request, completed while current; not the client's
    // acknowledgement. The carrier keeps the request's checkpoint and the receipt's provenance.
    return std::move(request.result);
}

XdgPopupWindow::XdgPopupWindow(XdgPopupInterface *shellSurface)
    : XdgSurfaceWindow(shellSurface->xdgSurface())
    , m_shellSurface(shellSurface)
{
    setOutput(workspace()->activeOutput());
    setMoveResizeOutput(workspace()->activeOutput());
    setSkipSwitcher(true);

    m_windowType = WindowType::Unknown;

    connect(shellSurface, &XdgPopupInterface::grabRequested,
            this, &XdgPopupWindow::handleGrabRequested);
    connect(shellSurface, &XdgPopupInterface::initializeRequested,
            this, &XdgPopupWindow::initialize);
    connect(shellSurface, &XdgPopupInterface::repositionRequested,
            this, &XdgPopupWindow::handleRepositionRequested);
    connect(shellSurface, &XdgPopupInterface::aboutToBeDestroyed,
            this, &XdgPopupWindow::destroyWindow);
}

void XdgPopupWindow::handleRoleCommit()
{
    m_windowGeometry = snapToPixels(m_shellSurface->xdgSurface()->windowGeometry(), targetScale());

    RectF frameGeometry(pos(), clientSizeToFrameSize(m_windowGeometry.size()));
    if (const XdgSurfaceConfigure *configureEvent = lastAcknowledgedConfigure()) {
        frameGeometry.moveTopLeft(configureEvent->bounds.topLeft());
    }

    updateGeometry(frameGeometry);
}

void XdgPopupWindow::handleRoleDestroyed()
{
    if (transientFor()) {
        disconnect(transientFor(), &Window::frameGeometryChanged,
                   this, &XdgPopupWindow::relayout);
        disconnect(transientFor(), &Window::closed,
                   this, &XdgPopupWindow::popupDone);
    }

    m_shellSurface->disconnect(this);

    XdgSurfaceWindow::handleRoleDestroyed();
}

void XdgPopupWindow::handleRepositionRequested(quint32 token)
{
    m_repositionToken = token;

    if (m_isInitialized) {
        updateRelativePlacement();
        relayout();
    }
}

void XdgPopupWindow::updateRelativePlacement()
{
    const QPointF parentPosition = transientFor()->nextFramePosToClientPos(transientFor()->pos());
    const RectF bounds = workspace()->clientArea(transientFor()->isFullScreen() ? FullScreenArea : PlacementArea, transientFor()).translated(-parentPosition);
    const XdgPositioner positioner = m_shellSurface->positioner();

    m_relativePlacement = positioner.placement(bounds);
}

void XdgPopupWindow::relayout()
{
    if (m_shellSurface->positioner().isReactive()) {
        updateRelativePlacement();
    }
    place(transientPlacement());
    scheduleConfigure();
}

XdgPopupWindow::~XdgPopupWindow()
{
}

bool XdgPopupWindow::hasPopupGrab() const
{
    return m_haveExplicitGrab;
}

void XdgPopupWindow::popupDone()
{
    m_shellSurface->sendPopupDone();
    destroyWindow();
}

bool XdgPopupWindow::isPopupWindow() const
{
    return true;
}

bool XdgPopupWindow::isTransient() const
{
    return true;
}

bool XdgPopupWindow::isPlaceable() const
{
    return false;
}

bool XdgPopupWindow::isResizable() const
{
    return false;
}

bool XdgPopupWindow::isMovable() const
{
    return false;
}

bool XdgPopupWindow::isMovableAcrossScreens() const
{
    return false;
}

RectF XdgPopupWindow::transientPlacement() const
{
    const QPointF parentPosition = transientFor()->nextFramePosToClientPos(transientFor()->pos());
    return m_relativePlacement.translated(parentPosition);
}

bool XdgPopupWindow::isCloseable() const
{
    return false;
}

void XdgPopupWindow::closeWindow()
{
}

bool XdgPopupWindow::wantsInput() const
{
    return false;
}

bool XdgPopupWindow::acceptsFocus() const
{
    return false;
}

XdgSurfaceConfigure *XdgPopupWindow::sendRoleConfigure()
{
    surface()->setPreferredBufferScale(nextTargetScale());
    surface()->setPreferredBufferTransform(preferredBufferTransform());
    surface()->setPreferredColorDescription(preferredColorDescription());

    if (m_repositionToken) {
        m_shellSurface->sendRepositioned(*m_repositionToken);
        m_repositionToken.reset();
    }

    const quint32 serial = m_shellSurface->sendConfigure(m_relativePlacement);

    XdgSurfaceConfigure *configureEvent = new XdgSurfaceConfigure();
    configureEvent->bounds = moveResizeGeometry();
    configureEvent->serial = serial;
    configureEvent->gravity = m_configureGravity;
    configureEvent->scale = m_nextTargetScale;

    return configureEvent;
}

void XdgPopupWindow::handleGrabRequested(SeatInterface *seat, quint32 serial)
{
    m_haveExplicitGrab = true;
}

void XdgPopupWindow::initialize()
{
    Window *parent = waylandServer()->findWindow(m_shellSurface->parentSurface());
    if (!parent) {
        popupDone();
        return;
    }

    parent->addTransient(this);
    setTransientFor(parent);
    setDesktops(parent->desktops());
#if KWIN_BUILD_ACTIVITIES
    setOnActivities(parent->activities());
#endif

    updateRelativePlacement();
    connect(parent, &Window::frameGeometryChanged, this, &XdgPopupWindow::relayout);
    connect(parent, &Window::closed, this, &XdgPopupWindow::popupDone);

    place(transientPlacement());
    scheduleConfigure();

    m_isInitialized = true;
}

void XdgPopupWindow::doSetNextTargetScale()
{
    if (isDeleted()) {
        return;
    }
    if (m_shellSurface->isConfigured()) {
        scheduleConfigure();
    }
}

void XdgPopupWindow::doSetPreferredBufferTransform()
{
    if (isDeleted()) {
        return;
    }
    if (m_shellSurface->isConfigured()) {
        scheduleConfigure();
    }
}

void XdgPopupWindow::doSetPreferredColorDescription()
{
    if (isDeleted()) {
        return;
    }
    if (m_shellSurface->isConfigured()) {
        scheduleConfigure();
    }
}

} // namespace KWin

#include "moc_xdgshellwindow.cpp"
