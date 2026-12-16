/*
    SPDX-FileCopyrightText: 2021 Vlad Zahorodnii <vlad.zahorodnii@kde.org>

    SPDX-License-Identifier: GPL-2.0-or-later
*/

#include "scene/windowitem.h"
#include "core/renderbackend.h"
#include "decorations/decoratedwindow.h"
#include "effect/effecthandler.h"
#include "input.h"
#include "internalwindow.h"
#include "options.h"
#include "pointer_input.h"
#include "scene/decorationitem.h"
#include "scene/scene.h"
#include "scene/shadowitem.h"
#include "scene/surfaceitem_internal.h"
#include "scene/surfaceitem_wayland.h"
#include "virtualdesktops.h"
#include "wayland/seat.h"
#include "wayland/surface.h"
#include "wayland_server.h"
#include "window.h"
#include "workspace.h"
#if KWIN_BUILD_X11
#include "x11window.h"
#endif

#include <KDecoration3/Decoration>

#include <QCoreApplication>
#include <QEasingCurve>
#include <QHoverEvent>

#include <algorithm>
#include <cmath>
#include <ranges>

namespace KWin
{

namespace
{

bool isValidLayoutRect(const RectF &rect)
{
    return std::isfinite(rect.x()) && std::isfinite(rect.y())
        && std::isfinite(rect.width()) && std::isfinite(rect.height())
        && rect.width() > 0 && rect.height() > 0;
}

QTransform layoutPaintTransform(const RectF &shown, const RectF &committed)
{
    if (!isValidLayoutRect(shown) || !isValidLayoutRect(committed)) {
        return {};
    }
    const qreal sx = shown.width() / committed.width();
    const qreal sy = shown.height() / committed.height();
    const qreal dx = shown.x() - committed.x();
    const qreal dy = shown.y() - committed.y();
    if (!std::isfinite(sx) || !std::isfinite(sy) || !std::isfinite(dx) || !std::isfinite(dy)) {
        return {};
    }
    return QTransform(sx, 0, 0, sy, dx, dy);
}

SceneView *primaryLayoutView(const WindowItem *item, const Window *window)
{
    const LogicalOutput *output = window->output();
    const Scene *scene = item->scene();
    if (!output || !scene) {
        return nullptr;
    }
    const auto views = scene->sceneViews();
    auto relevant = views | std::views::filter([output](SceneView *view) {
        return view->backendOutput() && view->logicalOutput() == output;
    });
    auto it = std::ranges::max_element(relevant, [](SceneView *left, SceneView *right) {
        return left->refreshRate() < right->refreshRate();
    });
    return it == relevant.end() ? nullptr : *it;
}

void scheduleLayoutFrame(WindowItem *item)
{
    item->windowContainer()->scheduleFrame();
    if (auto *view = primaryLayoutView(item, item->window())) {
        view->scheduleRepaint(item);
    }
}

// Use the same output acknowledgement as Wayland presentation feedback. Predicted or
// discarded frames must not move the click target on their own.
class LayoutPresentationFeedback : public PresentationFeedback
{
public:
    LayoutPresentationFeedback(std::function<void(std::chrono::nanoseconds)> update, std::function<void()> dropped)
        : m_update(std::move(update))
        , m_dropped(std::move(dropped))
    {
    }

    ~LayoutPresentationFeedback() override
    {
        if (m_dropped) {
            m_dropped();
        }
    }

    void presented(OutputFrame *, std::chrono::nanoseconds timestamp, PresentationMode, PresentationFeedbackFlags) override
    {
        m_dropped = {};
        m_update(timestamp);
    }

private:
    std::function<void(std::chrono::nanoseconds)> m_update;
    std::function<void()> m_dropped;
};

} // namespace

WindowItem::WindowItem(Window *window, Item *parent)
    : Item(parent)
    , m_windowContainer(std::make_unique<Item>(this))
    , m_window(window)
{
    connect(window, &Window::decorationChanged, this, &WindowItem::updateDecorationItem);
    updateDecorationItem();

    connect(window, &Window::shadowChanged, this, &WindowItem::updateShadowItem);
    updateShadowItem();

    connect(window, &Window::frameGeometryChanged, this, &WindowItem::updateGeometry);
    updateGeometry();

    connect(window, &Window::layoutTransitionRequested, this, &WindowItem::startLayoutTransition);
    connect(window, &Window::interactiveMoveResizeStarted, this, &WindowItem::finishLayoutTransition);
    connect(window, &Window::maximizedAboutToChange, this, &WindowItem::finishLayoutTransition);
    connect(window, &Window::frameGeometryAboutToChange, this, [this]() {
        if (m_layoutTransition && m_window->isRequestedFullScreen()) {
            finishLayoutTransition();
        }
    });
    connect(window, &Window::fullScreenChanged, this, &WindowItem::finishLayoutTransition);
    connect(window, &Window::maximizedChanged, this, &WindowItem::finishLayoutTransition);
    connect(window, &Window::outputChanged, this, &WindowItem::finishLayoutTransition);
    connect(window, &Window::nextTargetScaleChanged, this, &WindowItem::finishLayoutTransition);
    connect(window, &Window::targetScaleChanged, this, &WindowItem::finishLayoutTransition);
    connect(workspace(), &Workspace::outputsChanged, this, &WindowItem::finishLayoutTransition);
    connect(waylandServer()->seat(), &SeatInterface::dragStarted, this, &WindowItem::finishLayoutTransition);
    const auto animationSpeedChanged = [this]() {
        if (!(options->animationTimeFactor() > 0)) {
            finishLayoutTransition();
        }
    };
    connect(options, &Options::animationSpeedChanged, this, animationSpeedChanged);
    connect(options, &Options::configChanged, this, animationSpeedChanged);
    if (!window->readyForPainting()) {
        connect(window, &Window::readyForPaintingChanged, this, &WindowItem::updateVisibility);
    }
    connect(window, &Window::lockScreenOverlayChanged, this, &WindowItem::updateVisibility);
    connect(window, &Window::minimizedChanged, this, &WindowItem::updateVisibility);
    connect(window, &Window::hiddenChanged, this, &WindowItem::updateVisibility);
    connect(window, &Window::hiddenByShowDesktopChanged, this, &WindowItem::updateVisibility);
    connect(window, &Window::activitiesChanged, this, &WindowItem::updateVisibility);
    connect(window, &Window::desktopsChanged, this, &WindowItem::updateVisibility);
    connect(window, &Window::offscreenRenderingChanged, this, &WindowItem::updateVisibility);
    connect(window, &Window::interactiveMoveResizeFinished, this, &WindowItem::updateVisibility);
    connect(window, &Window::outputChanged, this, &WindowItem::updateVisibility);
    connect(waylandServer(), &WaylandServer::lockStateChanged, this, &WindowItem::updateVisibility);
    connect(workspace(), &Workspace::currentActivityChanged, this, &WindowItem::updateVisibility);
    connect(workspace(), &Workspace::currentDesktopChanged, this, &WindowItem::updateVisibility);
    connect(workspace(), &Workspace::dpmsStateChanged, this, &WindowItem::updateVisibility);
    updateVisibility();

    connect(window, &Window::opacityChanged, this, &WindowItem::updateOpacity);
    connect(window, &Window::opacityChanged, this, &WindowItem::markDamaged);
    updateOpacity();

    connect(window, &Window::stackingOrderChanged, this, &WindowItem::updateStackingOrder);
    updateStackingOrder();

    connect(window, &Window::closed, this, &WindowItem::freeze);
    connect(window, &Window::closed, this, &WindowItem::finishLayoutTransition);

    m_effectWindow = std::make_unique<EffectWindow>(this);
}

WindowItem::~WindowItem()
{
}

bool WindowItem::canAnimateLayout() const
{
    return isVisible() && workspace()->dpmsState() == Workspace::DpmsState::On
        && !m_window->isDeleted() && !m_window->isInteractiveMove()
        && !m_window->isInteractiveResize() && m_window->isOnCurrentDesktop()
        && m_window->isOnCurrentActivity() && !m_window->isMinimized()
        && !m_window->isHidden() && !m_window->isHiddenByShowDesktop()
        && !m_window->isFullScreen() && !m_window->isRequestedFullScreen()
        && m_window->maximizeMode() == MaximizeRestore && m_window->requestedMaximizeMode() == MaximizeRestore
        && !hasEffects() && (!effects || !effects->activeFullScreenEffect())
        && !waylandServer()->seat()->isDrag();
}

void WindowItem::startLayoutTransition(const RectF &previous, const RectF &accepted)
{
    const qreal factor = options->animationTimeFactor();
    if (!m_presentedLayoutFrame || !canAnimateLayout() || !std::isfinite(factor) || factor <= 0
        || !isValidLayoutRect(previous) || !isValidLayoutRect(accepted)
        || !isValidLayoutRect(*m_presentedLayoutFrame)) {
        finishLayoutTransition();
        return;
    }
    const auto *output = m_window->output();
    if (!output) {
        finishLayoutTransition();
        return;
    }
    // A single presentation timestamp cannot describe pixels on two outputs, and
    // off-viewport or cross-output shadow-shifted poses cannot reliably advance frames.
    if (workspace()->outputs().size() > 1) {
        const RectF localBounds = boundingRect();
        const QTransform fromTransform = layoutPaintTransform(*m_presentedLayoutFrame, accepted);
        const RectF fromSceneBounds = fromTransform.mapRect(localBounds).translated(accepted.topLeft());
        const RectF toSceneBounds = localBounds.translated(accepted.topLeft());
        if (!output->geometryF().contains(*m_presentedLayoutFrame) || !output->geometryF().contains(accepted)
            || workspace()->outputAt(fromSceneBounds.center()) != output
            || workspace()->outputAt(toSceneBounds.center()) != output) {
            finishLayoutTransition();
            return;
        }
    } else if (!output->geometryF().intersects(*m_presentedLayoutFrame) || !output->geometryF().intersects(accepted)) {
        finishLayoutTransition();
        return;
    }
    if (!m_layoutTransition && *m_presentedLayoutFrame == accepted) {
        return;
    }
    const std::chrono::duration<double> duration(0.25 * factor);
    if (duration.count() <= 0) {
        finishLayoutTransition();
        return;
    }
    ++m_layoutTargetSerial;
    m_layoutTransition = LayoutTransition{*m_presentedLayoutFrame, accepted, duration, std::nullopt};
    // A timed client commit can accept geometry during scene traversal, after this item
    // was prepared. That very paint must still use the last displayed pose.
    setTransform(layoutPaintTransform(*m_presentedLayoutFrame, accepted));
    m_paintedLayoutFrame = m_presentedLayoutFrame;
    scheduleLayoutFrame(this);
    updateLayoutInput();
}

void WindowItem::finishLayoutTransition()
{
    ++m_layoutPresentationEpoch;
    m_lastLayoutPresentation.reset();
    m_presentedLayoutFrame.reset();
    m_paintedLayoutFrame.reset();
    if (m_layoutTransition) {
        m_layoutTransition.reset();
        setTransform(QTransform());
        updateLayoutInput();
    }
}

void WindowItem::updateLayoutInput()
{
    const QPointer<Window> window(m_window);
    auto *seat = waylandServer()->seat();
    if (auto *target = seat->dragSurface(); target && window && window->surface() && target->mainSurface() == window->surface()) {
        // The grab began with the displayed mapping. Keep its target when releasing the transform.
        QMatrix4x4 transformation;
        transformation.translate(-QVector3D(target->mapToMainSurface(QPointF())));
        transformation *= window->inputTransformation();
        seat->setDragTarget(nullptr, target, seat->dragPosition(), transformation);
    }
    Q_EMIT window->inputTransformationChanged();
    if (auto pointer = input() ? input()->pointer() : nullptr; window && pointer) {
        const auto oldDeco = pointer->decoration();
        const bool keepFocus = pointer->focus() == window.data();
        pointer->update();
        if (window && !window->isDeleted()) {
            if (keepFocus && pointer->focus() == window.data()) {
                seat->refreshPointerPosition();
            }
            if (oldDeco && oldDeco == pointer->decoration() && oldDeco->window() == window.data()
                && !window->isInteractiveMove() && !window->isInteractiveResize() && !pointer->areButtonsPressed()) {
                const QPointF localPos = window->mapToFrame(pointer->pos());
                QHoverEvent event(QEvent::HoverMove, localPos, localPos);
                QCoreApplication::instance()->sendEvent(oldDeco->decoration(), &event);
                if (window && !window->isDeleted()) {
                    window->processDecorationMove(localPos, pointer->pos());
                }
            }
        }
    }
}

QTransform WindowItem::layoutTransitionInputTransform() const
{
    if (!m_layoutTransition || !m_presentedLayoutFrame) {
        return {};
    }
    const auto &shown = *m_presentedLayoutFrame;
    const RectF committed = m_window->frameGeometry();
    if (!isValidLayoutRect(shown) || !isValidLayoutRect(committed)) {
        return {};
    }
    const qreal sx = committed.width() / shown.width();
    const qreal sy = committed.height() / shown.height();
    const qreal tx = committed.x() - shown.x() * sx;
    const qreal ty = committed.y() - shown.y() * sy;
    if (!std::isfinite(sx) || !std::isfinite(sy) || !std::isfinite(tx) || !std::isfinite(ty)) {
        return {};
    }
    return QTransform(sx, 0, 0, sy, tx, ty);
}

void WindowItem::handlePrepareFrame(SceneView *view, std::chrono::nanoseconds timestamp)
{
    if (!m_layoutTransition || !view) {
        return;
    }
    if (view->logicalOutput() != m_window->output()) {
        if (view->backendOutput()) {
            finishLayoutTransition();
        }
        return;
    }
    if (view != primaryLayoutView(this, m_window)) {
        return;
    }
    auto &motion = *m_layoutTransition;
    if (!canAnimateLayout() || motion.to != m_window->frameGeometry()) {
        finishLayoutTransition();
        return;
    }
    if (!motion.start) {
        motion.start = timestamp;
        // A frame built for the old target can reach the output before our first paint.
        motion.from = m_presentedLayoutFrame.value_or(motion.from);
    }
    const qreal elapsed = (timestamp - *motion.start) / motion.duration;
    const qreal progress = QEasingCurve(QEasingCurve::OutCubic).valueForProgress(std::clamp(elapsed, 0.0, 1.0));
    const auto interpolate = [progress](qreal from, qreal to) {
        return std::lerp(from, to, progress);
    };
    const RectF shown(interpolate(motion.from.x(), motion.to.x()),
                      interpolate(motion.from.y(), motion.to.y()),
                      interpolate(motion.from.width(), motion.to.width()),
                      interpolate(motion.from.height(), motion.to.height()));
    setTransform(layoutPaintTransform(shown, motion.to));
    m_paintedLayoutFrame = shown;
}

void WindowItem::handleFramePainted(SceneView *view, LogicalOutput *output, OutputFrame *frame, std::chrono::milliseconds)
{
    if (!frame || !view || !output || output != m_window->output() || view != primaryLayoutView(this, m_window) || !canAnimateLayout()) {
        return;
    }
    const RectF shown = m_paintedLayoutFrame.value_or(m_window->frameGeometry());
    if (shown.isEmpty() || (!m_layoutTransition && m_presentedLayoutFrame == shown)) {
        return;
    }
    const auto epoch = m_layoutPresentationEpoch;
    const auto targetSerial = m_layoutTargetSerial;
    const auto presented = [guard = QPointer(this), shown, epoch, targetSerial](std::chrono::nanoseconds timestamp) {
        if (!guard || guard->m_layoutPresentationEpoch != epoch || !guard->canAnimateLayout()
            || (guard->m_lastLayoutPresentation && timestamp < *guard->m_lastLayoutPresentation)) {
            return;
        }
        guard->m_lastLayoutPresentation = timestamp;
        const bool changed = guard->m_presentedLayoutFrame != shown;
        guard->m_presentedLayoutFrame = shown;
        if (guard->m_layoutTransition) {
            if (targetSerial == guard->m_layoutTargetSerial && shown == guard->m_layoutTransition->to) {
                guard->m_layoutTransition.reset();
                guard->m_paintedLayoutFrame.reset();
            } else if (targetSerial == guard->m_layoutTargetSerial && !guard->m_layoutTransition->start) {
                guard->m_layoutTransition->start = timestamp;
            }
            if (changed) {
                guard->updateLayoutInput();
            }
            // Requests during prepare are ignored by the render loop.
            if (guard && guard->m_layoutTransition) {
                scheduleLayoutFrame(guard);
            }
        }
    };
    const auto dropped = [guard = QPointer(this), epoch]() {
        if (guard && guard->m_layoutPresentationEpoch == epoch && guard->m_layoutTransition) {
            // Even if the transform reached its target, the output never showed this paint.
            guard->scheduleRepaint(guard->boundingRect());
            scheduleLayoutFrame(guard);
        }
    };
    frame->addFeedback(std::make_shared<LayoutPresentationFeedback>(presented, dropped), {});
}

SurfaceItem *WindowItem::surfaceItem() const
{
    return m_surfaceItem.get();
}

DecorationItem *WindowItem::decorationItem() const
{
    return m_decorationItem.get();
}

ShadowItem *WindowItem::shadowItem() const
{
    return m_shadowItem.get();
}

Window *WindowItem::window() const
{
    return m_window;
}

EffectWindow *WindowItem::effectWindow() const
{
    return m_effectWindow.get();
}

Item *WindowItem::windowContainer() const
{
    return m_windowContainer.get();
}

void WindowItem::refVisible(int reason)
{
    if (reason & PAINT_DISABLED_BY_HIDDEN) {
        m_forceVisibleByHiddenCount++;
    }
    if (reason & PAINT_DISABLED_BY_DESKTOP) {
        m_forceVisibleByDesktopCount++;
    }
    if (reason & PAINT_DISABLED_BY_MINIMIZE) {
        m_forceVisibleByMinimizeCount++;
    }
    if (reason & PAINT_DISABLED_BY_ACTIVITY) {
        m_forceVisibleByActivityCount++;
    }
    updateVisibility();
}

void WindowItem::unrefVisible(int reason)
{
    if (reason & PAINT_DISABLED_BY_HIDDEN) {
        Q_ASSERT(m_forceVisibleByHiddenCount > 0);
        m_forceVisibleByHiddenCount--;
    }
    if (reason & PAINT_DISABLED_BY_DESKTOP) {
        Q_ASSERT(m_forceVisibleByDesktopCount > 0);
        m_forceVisibleByDesktopCount--;
    }
    if (reason & PAINT_DISABLED_BY_MINIMIZE) {
        Q_ASSERT(m_forceVisibleByMinimizeCount > 0);
        m_forceVisibleByMinimizeCount--;
    }
    if (reason & PAINT_DISABLED_BY_ACTIVITY) {
        Q_ASSERT(m_forceVisibleByActivityCount > 0);
        m_forceVisibleByActivityCount--;
    }
    updateVisibility();
}

void WindowItem::elevate()
{
    // Not ideal, but it's also highly unlikely that there are more than 1000 windows. The
    // elevation constantly increases so it's possible to force specific stacking order. It
    // can potentially overflow, but it's unlikely to happen because windows are elevated
    // rarely.
    static int elevation = 1000;

    m_elevation = elevation++;
    updateStackingOrder();
}

void WindowItem::deelevate()
{
    m_elevation.reset();
    updateStackingOrder();
}

bool WindowItem::computeVisibility() const
{
    if (!m_window->readyForPainting()) {
        return false;
    }
    if (waylandServer()->isScreenLocked()) {
        return m_window->isLockScreen() || m_window->isInputMethod() || m_window->isLockScreenOverlay();
    }
    // The window must remain visible during interactive/move resize, even if it's dragged to a desktop where it can't be due to window rules etc.
    if (m_window->isInteractiveResize() || m_window->isInteractiveMove()) {
        return true;
    }
    if (!m_window->isOnCurrentDesktop()) {
        if (m_forceVisibleByDesktopCount == 0) {
            return false;
        }
    }
    if (!m_window->isOnCurrentActivity()) {
        if (m_forceVisibleByActivityCount == 0) {
            return false;
        }
    }
    if (m_window->isMinimized()) {
        if (m_forceVisibleByMinimizeCount == 0) {
            return false;
        }
    }
    if (m_window->isHidden() || m_window->isHiddenByShowDesktop()) {
        if (m_forceVisibleByHiddenCount == 0) {
            return false;
        }
    }
    return true;
}

void WindowItem::updateVisibility()
{
    const bool visible = computeVisibility();
    const bool dpmsOff = workspace()->dpmsState() != Workspace::DpmsState::On;
    if (!visible || dpmsOff || m_window->isHidden() || m_window->isHiddenByShowDesktop() || m_window->isMinimized()) {
        finishLayoutTransition();
    }
    setVisible(visible);

    if (m_window->readyForPainting()) {
        m_window->setSuspended((!visible || dpmsOff) && !m_window->isOffscreenRendering());
    }
}

void WindowItem::updateGeometry()
{
    setPosition(m_window->pos());
    m_windowContainer->setSize(m_window->frameGeometry().size());
    if (m_layoutTransition && m_window->frameGeometry() != m_layoutTransition->to) {
        m_layoutTransition.reset();
        m_paintedLayoutFrame.reset();
        setTransform(QTransform());
        updateLayoutInput();
    }
}

void WindowItem::addSurfaceItemDamageConnects(Item *item)
{
    auto surfaceItem = static_cast<SurfaceItem *>(item);
    connect(surfaceItem, &SurfaceItem::damaged, this, &WindowItem::markDamaged);
    connect(surfaceItem, &SurfaceItem::childAdded, this, &WindowItem::addSurfaceItemDamageConnects);
    connect(surfaceItem, &SurfaceItem::childRemoved, this, &WindowItem::markDamaged);
    connect(surfaceItem, &SurfaceItem::visibleChanged, this, &WindowItem::markDamaged);
    const auto childItems = item->childItems();
    for (const auto &child : childItems) {
        addSurfaceItemDamageConnects(child);
    }
}

void WindowItem::updateSurfaceItem(std::unique_ptr<SurfaceItem> &&surfaceItem)
{
    m_surfaceItem = std::move(surfaceItem);

    if (m_surfaceItem) {
        connect(m_window, &Window::bufferGeometryChanged, this, &WindowItem::updateSurfacePosition);
        connect(m_window, &Window::frameGeometryChanged, this, &WindowItem::updateSurfacePosition);
        connect(m_window, &Window::borderRadiusChanged, this, &WindowItem::updateBorderRadius);
        addSurfaceItemDamageConnects(m_surfaceItem.get());

        updateSurfacePosition();
        updateBorderRadius();
    } else {
        disconnect(m_window, &Window::bufferGeometryChanged, this, &WindowItem::updateSurfacePosition);
        disconnect(m_window, &Window::frameGeometryChanged, this, &WindowItem::updateSurfacePosition);
        disconnect(m_window, &Window::borderRadiusChanged, this, &WindowItem::updateBorderRadius);
    }
}

void WindowItem::updateSurfacePosition()
{
    const RectF bufferGeometry = m_window->bufferGeometry();
    const RectF frameGeometry = m_window->frameGeometry();

    m_surfaceItem->setPosition(bufferGeometry.topLeft() - frameGeometry.topLeft());
}

void WindowItem::updateBorderRadius()
{
    m_windowContainer->setBorderRadius(m_window->borderRadius());
}

void WindowItem::updateShadowItem()
{
    Shadow *shadow = m_window->shadow();
    if (shadow) {
        if (!m_shadowItem || m_shadowItem->shadow() != shadow) {
            m_shadowItem = std::make_unique<ShadowItem>(shadow, m_window, this);
        }
        m_shadowItem->stackBefore(m_windowContainer.get());
        markDamaged();
    } else {
        m_shadowItem.reset();
    }
}

void WindowItem::updateDecorationItem()
{
    if (m_window->isDeleted()) {
        return;
    }
    if (m_window->decoration()) {
        m_decorationItem = std::make_unique<DecorationItem>(m_window->decoration(), m_window, m_windowContainer.get());
        if (m_surfaceItem) {
            m_decorationItem->stackBefore(m_surfaceItem.get());
        }
        connect(m_window->decoration(), &KDecoration3::Decoration::damaged, this, &WindowItem::markDamaged);
        markDamaged();
    } else {
        m_decorationItem.reset();
    }
}

void WindowItem::updateOpacity()
{
    setOpacity(m_window->opacity());
}

void WindowItem::updateStackingOrder()
{
    if (m_elevation.has_value()) {
        setZ(m_elevation.value());
    } else {
        setZ(m_window->stackingOrder());
    }
}

void WindowItem::markDamaged()
{
    Q_EMIT m_window->damaged(m_window);
}

void WindowItem::freeze()
{
    if (m_surfaceItem) {
        m_surfaceItem->freeze();
    }
}

#if KWIN_BUILD_X11
WindowItemX11::WindowItemX11(X11Window *window, Item *parent)
    : WindowItem(window, parent)
{
    initialize();

    // Xwayland windows and Wayland surfaces are associated asynchronously.
    connect(window, &Window::surfaceChanged, this, &WindowItemX11::initialize);
}

void WindowItemX11::initialize()
{
    if (!window()->surface()) {
        updateSurfaceItem(nullptr);
    } else {
        updateSurfaceItem(std::make_unique<SurfaceItemXwayland>(static_cast<X11Window *>(window()), m_windowContainer.get()));
    }
}
#endif

WindowItemWayland::WindowItemWayland(Window *window, Item *parent)
    : WindowItem(window, parent)
{
    updateSurfaceItem(std::make_unique<SurfaceItemWayland>(window->surface(), m_windowContainer.get()));
}

WindowItemInternal::WindowItemInternal(InternalWindow *window, Item *parent)
    : WindowItem(window, parent)
{
    updateSurfaceItem(std::make_unique<SurfaceItemInternal>(window, m_windowContainer.get()));
}

} // namespace KWin

#include "moc_windowitem.cpp"
