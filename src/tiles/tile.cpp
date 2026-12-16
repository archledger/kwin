/*
    KWin - the KDE window manager
    This file is part of the KDE project.

    SPDX-FileCopyrightText: 2022 Marco Martin <mart@kde.org>
    SPDX-FileCopyrightText: 2026 Vlad Zahorodnii <vlad.zahorodnii@kde.org>

    SPDX-License-Identifier: GPL-2.0-or-later
*/

#include "tile.h"
#include "core/output.h"
#include "effect/globals.h"
#include "quicktile.h"
#include "tilemanager.h"
#include "virtualdesktops.h"
#include "window.h"
#include "workspace.h"

#include <QJSEngine>

#include <cmath>

namespace KWin
{

static const qreal siblingThresholdInPixels = 50;
static const qreal splitThresholdFraction = 0.25;

QDebug operator<<(QDebug debug, const Tile *tile)
{
    QDebugStateSaver saver(debug);
    debug.nospace();
    if (tile) {
        debug << tile->metaObject()->className() << '(' << static_cast<const void *>(tile);
        debug << ", relativeGeometry=" << tile->relativeGeometry() << ", direction=" << tile->layoutDirection();
        debug << ')';
    } else {
        debug << "Tile(0x0)";
    }
    return debug;
}

Tile::Tile(TileManager *tiling, Tile *parent)
    : Tile(tiling, parent, Type::Native)
{
}

Tile::Tile(TileManager *tiling, Tile *parent, Type type)
    : QObject(parent)
    , m_parentTile(parent)
    , m_tiling(tiling)
    , m_type(type)
{
    QJSEngine::setObjectOwnership(this, QJSEngine::CppOwnership);

    if (m_parentTile) {
        m_padding = m_parentTile->padding();
        m_desktop = m_parentTile->desktop();
    }
    if (m_tiling) {
        connect(m_tiling, &QObject::destroyed, this, [this]() {
            m_tiling = nullptr;
        });
    }
    connect(Workspace::self(), &Workspace::configChanged, this, &Tile::windowGeometryChanged);
    connect(Workspace::self(), &Workspace::windowRemoved, this, &Tile::unmanage);
}

Tile::~Tile()
{
    for (auto *t : std::as_const(m_children)) {
        // Prevents access upon child tiles destruction
        t->m_parentTile = nullptr;
    }
    if (m_parentTile) {
        m_parentTile->removeChild(this);
        m_parentTile = nullptr;
    }

    if (isTransient()) {
        // The controller must detach members before destruction, never reassign them manually.
        Q_ASSERT(m_windows.isEmpty());
        return;
    }

    if (m_windows.isEmpty() || !m_tiling || m_tiling->tearingDown()) {
        return;
    }
    const QPointer<TileManager> tiling(m_tiling);

    // TODO: Look for alternative designs to evacuate windows from removed tiles.
    QList<QPointer<Window>> windows;
    windows.reserve(m_windows.size());
    for (Window *w : std::as_const(m_windows)) {
        windows.append(w);
    }
    for (const QPointer<Window> &w : std::as_const(windows)) {
        if (!w) {
            continue;
        }
        if (m_quickTileMode != QuickTileFlag::Custom) {
            unmanage(w);
        } else {
            QPointer<Tile> tile;
            if (tiling && !tiling->tearingDown()) {
                if (RootTile *root = tiling->rootTile(m_desktop)) {
                    tile = root->pick(w->moveResizeGeometry().center());
                }
            }
            unmanage(w);
            if (tile && w && !w->isDeleted()) {
                tile->manage(w);
            }
        }
    }
}

VirtualDesktop *Tile::desktop() const
{
    return m_desktop;
}

TileManager *Tile::manager() const
{
    return m_tiling;
}

bool Tile::isActive() const
{
    return m_tiling && m_tiling->output()
        && m_desktop == VirtualDesktopManager::self()->currentDesktop(m_tiling->output());
}

bool Tile::isTransient() const
{
    return m_type == Type::Transient;
}

bool Tile::supportsResizeGravity(Gravity gravity)
{
    if (isTransient() || !m_parentTile || m_parentTile->isTransient()) {
        return false;
    }

    switch (gravity) {
    case Gravity::Left:
        return m_relativeGeometry.left() > 0.0;
    case Gravity::Top:
        return m_relativeGeometry.top() > 0.0;
    case Gravity::Right:
        return m_relativeGeometry.right() < 1.0;
    case Gravity::Bottom:
        return m_relativeGeometry.bottom() < 1.0;
    case Gravity::TopLeft:
        return m_relativeGeometry.top() > 0.0 && m_relativeGeometry.left() > 0.0;
    case Gravity::TopRight:
        return m_relativeGeometry.top() > 0.0 && m_relativeGeometry.right() < 1.0;
    case Gravity::BottomLeft:
        return m_relativeGeometry.bottom() < 1.0 && m_relativeGeometry.left() > 0.0;
    case Gravity::BottomRight:
        return m_relativeGeometry.bottom() < 1.0 && m_relativeGeometry.right() < 1.0;
    case Gravity::Center:
    default:
        return false;
    }
}

Gravity Tile::resolveResizeGravity(Gravity gravity)
{
    if (supportsResizeGravity(gravity)) {
        return gravity;
    }

    const auto resolveEdge = [this](Gravity preferred, Gravity fallback) {
        if (supportsResizeGravity(preferred)) {
            return preferred;
        }
        if (supportsResizeGravity(fallback)) {
            return fallback;
        }
        return Gravity(Gravity::Center);
    };

    Gravity horizontal = Gravity::Center;
    Gravity vertical = Gravity::Center;

    switch (gravity) {
    case Gravity::Left:
    case Gravity::TopLeft:
    case Gravity::BottomLeft:
        horizontal = resolveEdge(Gravity::Left, Gravity::Right);
        break;
    case Gravity::Right:
    case Gravity::TopRight:
    case Gravity::BottomRight:
        horizontal = resolveEdge(Gravity::Right, Gravity::Left);
        break;
    default:
        break;
    }

    switch (gravity) {
    case Gravity::Top:
    case Gravity::TopLeft:
    case Gravity::TopRight:
        vertical = resolveEdge(Gravity::Top, Gravity::Bottom);
        break;
    case Gravity::Bottom:
    case Gravity::BottomLeft:
    case Gravity::BottomRight:
        vertical = resolveEdge(Gravity::Bottom, Gravity::Top);
        break;
    default:
        break;
    }

    if (horizontal == Gravity::Left) {
        if (vertical == Gravity::Top) {
            return Gravity::TopLeft;
        }
        if (vertical == Gravity::Bottom) {
            return Gravity::BottomLeft;
        }
        return Gravity::Left;
    }
    if (horizontal == Gravity::Right) {
        if (vertical == Gravity::Top) {
            return Gravity::TopRight;
        }
        if (vertical == Gravity::Bottom) {
            return Gravity::BottomRight;
        }
        return Gravity::Right;
    }
    return vertical;
}

void Tile::setRelativeGeometry(const RectF &geom)
{
    if (isTransient()) {
        return;
    }
    if (!std::isfinite(geom.x()) || !std::isfinite(geom.y())
        || !std::isfinite(geom.width()) || !std::isfinite(geom.height())) {
        return;
    }
    if (m_relativeGeometry == geom) {
        return;
    }

    m_relativeGeometry = geom;

    const QPointer<Tile> self(this);
    Q_EMIT relativeGeometryChanged();
    if (!self) {
        return;
    }
    Q_EMIT absoluteGeometryChanged();
    if (!self) {
        return;
    }
    Q_EMIT windowGeometryChanged();
    if (!self) {
        return;
    }

    if (isActive()) {
        QList<QPointer<Window>> windows;
        windows.reserve(m_windows.size());
        for (Window *w : std::as_const(m_windows)) {
            windows.append(w);
        }
        for (const QPointer<Window> &w : std::as_const(windows)) {
            if (!self) {
                return;
            }
            if (!w || w->isDeleted() || !m_windows.contains(w)) {
                continue;
            }
            w->ref();
            const auto lifetime = qScopeGuard([window = w.data()]() {
                window->unref();
            });
            // Resize only if we are the currently managing tile for that window
            w->moveResize(windowGeometry());
        }
    }
}

RectF Tile::relativeGeometry() const
{
    return m_relativeGeometry;
}

RectF Tile::absoluteGeometry() const
{
    return absoluteGeometryFor(m_relativeGeometry);
}

RectF Tile::absoluteGeometryFor(const RectF &relative) const
{
    if (!m_tiling || !m_tiling->output()) {
        return {};
    }
    const RectF workArea = workspace()->clientArea(MaximizeArea, m_tiling->output());

    return RectF(QPointF(std::lerp(workArea.left(), workArea.right(), relative.left()),
                         std::lerp(workArea.top(), workArea.bottom(), relative.top())),
                 QPointF(std::lerp(workArea.left(), workArea.right(), relative.right()),
                         std::lerp(workArea.top(), workArea.bottom(), relative.bottom())));
}

RectF Tile::absoluteGeometryInScreen() const
{
    if (!m_tiling || !m_tiling->output()) {
        return {};
    }
    return absoluteGeometry().translated(-m_tiling->output()->geometryF().topLeft());
}

RectF Tile::windowGeometry() const
{
    return windowGeometryFor(m_relativeGeometry);
}

RectF Tile::windowGeometryFor(const RectF &relative) const
{
    if (!m_tiling || !m_tiling->output()) {
        return {};
    }
    // Apply half padding between tiles and full against the screen edges
    QMarginsF effectiveMargins;
    effectiveMargins.setLeft(relative.left() > 0.0 ? m_padding / 2.0 : m_padding);
    effectiveMargins.setTop(relative.top() > 0.0 ? m_padding / 2.0 : m_padding);
    effectiveMargins.setRight(relative.right() < 1.0 ? m_padding / 2.0 : m_padding);
    effectiveMargins.setBottom(relative.bottom() < 1.0 ? m_padding / 2.0 : m_padding);

    const auto geom = absoluteGeometryFor(relative);
    return geom.intersected(m_tiling->output()->geometryF()) - effectiveMargins;
}

Qt::Edges Tile::constrainedEdges() const
{
    if (m_padding > 0) {
        return Qt::Edges();
    }

    Qt::Edges anchors;

    if (qFuzzyCompare(m_relativeGeometry.left(), 0)) {
        anchors |= Qt::LeftEdge;
    }
    if (qFuzzyCompare(m_relativeGeometry.top(), 0)) {
        anchors |= Qt::TopEdge;
    }
    if (qFuzzyCompare(m_relativeGeometry.right(), 1)) {
        anchors |= Qt::RightEdge;
    }
    if (qFuzzyCompare(m_relativeGeometry.bottom(), 1)) {
        anchors |= Qt::BottomEdge;
    }
    return anchors;
}

bool Tile::isRoot() const
{
    return !m_parentTile;
}

bool Tile::isLayout() const
{
    // Items with a single child are not allowed, unless the root which is *always* layout
    return m_children.count() > 0 || !m_parentTile;
}

bool Tile::canBeRemovedOnEmpty() const
{
    if (isTransient() || (m_parentTile && m_parentTile->isTransient())) {
        return false;
    }

    if (m_persistent) {
        return false;
    }

    if (m_quickTileMode != QuickTileFlag::Custom) {
        return false;
    }

    return m_children.isEmpty() && m_windows.isEmpty();
}

bool Tile::canBeRemoved() const
{
    // The root tile can *never* be removed
    return !isTransient() && m_parentTile && !m_parentTile->isTransient();
}

qreal Tile::padding() const
{
    // Assume padding is all the same
    return m_padding;
}

void Tile::setPadding(qreal padding)
{
    if (isTransient()) {
        return;
    }
    if (!std::isfinite(padding) || padding < 0) {
        return;
    }
    if (m_padding == padding) {
        return;
    }

    m_padding = padding;

    const QPointer<Tile> self(this);
    QList<QPointer<Tile>> children;
    children.reserve(m_children.size());
    for (Tile *t : std::as_const(m_children)) {
        children.append(t);
    }
    for (const QPointer<Tile> &t : std::as_const(children)) {
        if (!self) {
            return;
        }
        if (t && m_children.contains(t)) {
            t->setPadding(padding);
        }
    }
    if (!self) {
        return;
    }
    if (isActive()) {
        QList<QPointer<Window>> windows;
        windows.reserve(m_windows.size());
        for (Window *w : std::as_const(m_windows)) {
            windows.append(w);
        }
        for (const QPointer<Window> &w : std::as_const(windows)) {
            if (!self) {
                return;
            }
            if (!w || w->isDeleted() || !m_windows.contains(w)) {
                continue;
            }
            w->ref();
            const auto lifetime = qScopeGuard([window = w.data()]() {
                window->unref();
            });
            // Resize only if we are the currently managing tile for that window
            w->moveResize(windowGeometry());
        }
    }
    if (!self) {
        return;
    }

    Q_EMIT paddingChanged(padding);
    if (!self) {
        return;
    }
    Q_EMIT windowGeometryChanged();
}

QuickTileMode Tile::quickTileMode() const
{
    return m_quickTileMode;
}

void Tile::setQuickTileMode(QuickTileMode mode)
{
    if (isTransient()) {
        return;
    }
    m_quickTileMode = mode;
}

Tile *Tile::rootTile() const
{
    if (!m_parentTile) {
        return const_cast<Tile *>(this);
    }
    Tile *candidate = m_parentTile;
    while (candidate->parentTile()) {
        candidate = candidate->parentTile();
    }
    return candidate;
}

Tile *Tile::layoutReference(LayoutDirection layout) const
{
    Tile *candidate = m_parentTile;
    Tile *anchor = const_cast<Tile *>(this);

    while (candidate) {
        if (candidate->layoutDirection() == layout) {
            return anchor;
        }

        anchor = candidate;
        candidate = candidate->m_parentTile;
    }

    return nullptr;
}

void Tile::resizeBy(const QPointF &delta, Gravity gravity)
{
    Qt::Edges edges;
    switch (gravity) {
    case Gravity::TopLeft:
        edges = Qt::TopEdge | Qt::LeftEdge;
        break;
    case Gravity::BottomRight:
        edges = Qt::BottomEdge | Qt::RightEdge;
        break;
    case Gravity::BottomLeft:
        edges = Qt::BottomEdge | Qt::LeftEdge;
        break;
    case Gravity::TopRight:
        edges = Qt::TopEdge | Qt::RightEdge;
        break;
    case Gravity::Top:
        edges = Qt::TopEdge;
        break;
    case Gravity::Bottom:
        edges = Qt::BottomEdge;
        break;
    case Gravity::Left:
        edges = Qt::LeftEdge;
        break;
    case Gravity::Right:
        edges = Qt::RightEdge;
        break;
    case Gravity::Center:
        Q_UNREACHABLE();
        break;
    }

    resizeBy(delta, edges);
}

void Tile::resizeBy(qreal delta, Qt::Edge edge)
{
    if (!std::isfinite(delta)) {
        return;
    }
    if (edge & (Qt::LeftEdge | Qt::RightEdge)) {
        resizeBy(QPointF(delta, 0), edge);
    } else if (edge & (Qt::TopEdge | Qt::BottomEdge)) {
        resizeBy(QPointF(0, delta), edge);
    }
}

void Tile::resizeBy(const QPointF &deltaInPixels, Qt::Edges edges)
{
    if (isTransient() || !m_parentTile || m_parentTile->isTransient() || !m_tiling || !m_tiling->output()) {
        return;
    }

    if (!std::isfinite(deltaInPixels.x()) || !std::isfinite(deltaInPixels.y()) || deltaInPixels.isNull()) {
        return;
    }

    Tile *horizontalParent = nullptr;
    if (edges & (Qt::LeftEdge | Qt::RightEdge)) {
        if (Tile *reference = layoutReference(LayoutDirection::Horizontal)) {
            QList<Tile *> affected;
            qreal deltaSize;

            if (edges.testFlags(Qt::LeftEdge | Qt::RightEdge)) {
                deltaSize = deltaInPixels.x();
                affected.append(reference);
                if (const auto sibling = reference->previousSibling()) {
                    affected.append(sibling);
                }
                if (const auto sibling = reference->nextSibling()) {
                    affected.append(sibling);
                }
            } else if (edges.testFlag(Qt::LeftEdge)) {
                deltaSize = -deltaInPixels.x();
                affected.append(reference);
                if (const auto sibling = reference->previousSibling()) {
                    affected.append(sibling);
                }
            } else if (edges.testFlag(Qt::RightEdge)) {
                deltaSize = deltaInPixels.x();
                affected.append(reference);
                if (const auto sibling = reference->nextSibling()) {
                    affected.append(sibling);
                }
            }

            if (affected.size() > 1) {
                const RectF parentRectInPixels = reference->parentTile()->absoluteGeometry();
                const qreal deltaAsFraction = deltaSize / parentRectInPixels.width();

                qreal allowedDeltaAsFraction = deltaAsFraction;
                if (deltaAsFraction <= 0) {
                    const qreal minWidthAsFraction = reference->minWidthInPixels() / parentRectInPixels.width();
                    const qreal slack = std::min(0.0, minWidthAsFraction - reference->m_coverage.width());
                    allowedDeltaAsFraction = std::max(allowedDeltaAsFraction, slack);
                } else {
                    for (Tile *tile : std::as_const(affected)) {
                        if (tile != reference) {
                            const qreal minWidthAsFraction = tile->minWidthInPixels() / parentRectInPixels.width();
                            const qreal slack = std::max(0.0, tile->m_coverage.width() - minWidthAsFraction);
                            allowedDeltaAsFraction = std::min(allowedDeltaAsFraction, slack);
                        }
                    }
                }

                for (Tile *tile : std::as_const(affected)) {
                    const qreal adjustment = tile == reference
                        ? allowedDeltaAsFraction
                        : -allowedDeltaAsFraction / (affected.size() - 1);

                    tile->m_coverage.rwidth() += adjustment;
                }

                horizontalParent = reference->parentTile();
            }
        }
    }

    Tile *verticalParent = nullptr;
    if (edges & (Qt::TopEdge | Qt::BottomEdge)) {
        if (Tile *reference = layoutReference(LayoutDirection::Vertical)) {
            QList<Tile *> affected;
            qreal deltaSize;

            if (edges.testFlags(Qt::TopEdge | Qt::BottomEdge)) {
                deltaSize = deltaInPixels.y();
                affected.append(reference);
                if (const auto sibling = reference->previousSibling()) {
                    affected.append(sibling);
                }
                if (const auto sibling = reference->nextSibling()) {
                    affected.append(sibling);
                }
            } else if (edges.testFlag(Qt::TopEdge)) {
                deltaSize = -deltaInPixels.y();
                affected.append(reference);
                if (const auto sibling = reference->previousSibling()) {
                    affected.append(sibling);
                }
            } else if (edges.testFlag(Qt::BottomEdge)) {
                deltaSize = deltaInPixels.y();
                affected.append(reference);
                if (const auto sibling = reference->nextSibling()) {
                    affected.append(sibling);
                }
            }

            if (affected.size() > 1) {
                const RectF parentRectInPixels = reference->parentTile()->absoluteGeometry();
                const qreal deltaAsFraction = deltaSize / parentRectInPixels.height();

                qreal allowedDeltaAsFraction = deltaAsFraction;
                if (deltaAsFraction <= 0) {
                    const qreal minHeightAsFraction = reference->minHeightInPixels() / parentRectInPixels.height();
                    const qreal slack = std::min(0.0, minHeightAsFraction - reference->m_coverage.height());
                    allowedDeltaAsFraction = std::max(allowedDeltaAsFraction, slack);
                } else {
                    for (Tile *tile : std::as_const(affected)) {
                        if (tile != reference) {
                            const qreal minHeightAsFraction = tile->minHeightInPixels() / parentRectInPixels.height();
                            const qreal slack = std::max(0.0, tile->m_coverage.height() - minHeightAsFraction);
                            allowedDeltaAsFraction = std::min(allowedDeltaAsFraction, slack);
                        }
                    }
                }

                for (Tile *tile : std::as_const(affected)) {
                    const qreal adjustment = tile == reference
                        ? allowedDeltaAsFraction
                        : -allowedDeltaAsFraction / (affected.size() - 1);

                    tile->m_coverage.rheight() += adjustment;
                }

                verticalParent = reference->parentTile();
            }
        }
    }

    if (horizontalParent && verticalParent) {
        if (horizontalParent == m_parentTile) {
            // The vertical layout tile is higher in the tile tree.
            verticalParent->arrange();
        } else {
            horizontalParent->arrange();
        }

        return;
    }

    if (horizontalParent) {
        horizontalParent->arrange();
    } else if (verticalParent) {
        verticalParent->arrange();
    }
}

void Tile::resizeByFraction(const QPointF &delta, Qt::Edges edges)
{
    if (isTransient() || !m_parentTile || m_parentTile->isTransient()
        || !std::isfinite(delta.x()) || !std::isfinite(delta.y())
        || !m_tiling || !m_tiling->output()) {
        return;
    }

    const RectF parentRectInPixels = m_parentTile->absoluteGeometry();
    const QPointF deltaInPixels(delta.x() * parentRectInPixels.width(),
                                delta.y() * parentRectInPixels.height());

    resizeBy(deltaInPixels, edges);
}

void Tile::resizeFraction(const QSizeF &size)
{
    resizeByFraction(QPointF(size.width() - m_coverage.width(),
                             size.height() - m_coverage.height()),
                     Qt::TopEdge | Qt::BottomEdge | Qt::LeftEdge | Qt::RightEdge);
}

void Tile::resizeHorizontalFraction(qreal width)
{
    resizeByFraction(QPointF(width - m_coverage.width(), 0), Qt::LeftEdge | Qt::RightEdge);
}

void Tile::resizeVerticalFraction(qreal height)
{
    resizeByFraction(QPointF(0, height - m_coverage.height()), Qt::TopEdge | Qt::BottomEdge);
}

void Tile::arrange()
{
    if (isTransient() || quickTileMode() != QuickTileFlag::Custom) {
        return;
    }

    if (!isLayout()) {
        return;
    }

    if (m_layoutDirection == LayoutDirection::Horizontal) {
        qreal occupiedCoverage = 0;
        int emptyCount = 0;
        for (Tile *childTile : std::as_const(m_children)) {
            if (childTile->m_coverage.width()) {
                occupiedCoverage += childTile->m_coverage.width();
            } else {
                emptyCount++;
            }
        }

        qreal totalCoverage = 0;
        for (Tile *childTile : std::as_const(m_children)) {
            if (!childTile->m_coverage.width()) {
                qreal suggestedCoverage;
                if (occupiedCoverage < 0.9) {
                    suggestedCoverage = (1.0 - occupiedCoverage) / emptyCount;
                } else {
                    suggestedCoverage = 1.0 / m_children.size();
                }
                childTile->m_coverage.rwidth() = suggestedCoverage;
            }
            totalCoverage += childTile->m_coverage.width();
        }

        for (Tile *childTile : std::as_const(m_children)) {
            childTile->m_coverage.rwidth() /= totalCoverage;
            childTile->m_coverage.rheight() = 1;
        }

        qreal left = m_relativeGeometry.left();
        for (Tile *childTile : std::as_const(m_children)) {
            const RectF geometry(left,
                                 m_relativeGeometry.top(),
                                 m_relativeGeometry.width() * childTile->m_coverage.width(),
                                 m_relativeGeometry.height());
            left = geometry.right();

            childTile->setRelativeGeometry(geometry);
        }
    } else {
        qreal occupiedCoverage = 0;
        int emptyCount = 0;
        for (Tile *childTile : std::as_const(m_children)) {
            if (childTile->m_coverage.height()) {
                occupiedCoverage += childTile->m_coverage.height();
            } else {
                emptyCount++;
            }
        }

        qreal totalCoverage = 0;
        for (Tile *childTile : std::as_const(m_children)) {
            if (!childTile->m_coverage.height()) {
                qreal suggestedCoverage;
                if (occupiedCoverage < 0.9) {
                    suggestedCoverage = (1.0 - occupiedCoverage) / emptyCount;
                } else {
                    suggestedCoverage = 1.0 / m_children.size();
                }
                childTile->m_coverage.rheight() = suggestedCoverage;
            }
            totalCoverage += childTile->m_coverage.height();
        }

        for (Tile *childTile : std::as_const(m_children)) {
            childTile->m_coverage.rwidth() = 1;
            childTile->m_coverage.rheight() /= totalCoverage;
        }

        qreal top = m_relativeGeometry.top();
        for (Tile *childTile : std::as_const(m_children)) {
            const RectF geometry(m_relativeGeometry.left(),
                                 top,
                                 m_relativeGeometry.width(),
                                 m_relativeGeometry.height() * childTile->m_coverage.height());
            top = geometry.bottom();

            childTile->setRelativeGeometry(geometry);
        }
    }

    for (Tile *childTile : std::as_const(m_children)) {
        childTile->arrange();
    }

    Q_EMIT layoutModified();
}

bool Tile::manage(Window *window)
{
    if (isTransient()) {
        return false;
    }
    if (!window || window->isDeleted()) {
        // A deleted window is never reported as current successful management, not even as an
        // existing member: nothing can continue from it and nothing is stamped.
        return false;
    }
    if (!window->isResizable() || window->isAppletPopup()) {
        return false;
    }

    if (m_windows.contains(window)) {
        // An otherwise-valid public no-op is newer same-window intent for any older operation.
        window->noteTileMembershipChanged();
        return true;
    }

    // If the window is not on the same tile's desktop
    // it can't be added
    if (!window->isOnDesktop(m_desktop)) {
        return false;
    }
    if (!m_tiling || !m_tiling->output()) {
        return false;
    }

    // The public entry point establishes its own operation after the mutation-free rejections: the
    // qualified cancellation is its single stamp (a valid manual intent revokes automatic ownership
    // before any new membership is published), a current continuation enters the guarded step, a
    // refusal without effect selects the legacy remainder, and a supersession stops here with false.
    // The destination's identity is held across the cancellation's callbacks; nothing is entered
    // after it disappeared.
    window->ref();
    const auto lifetime = qScopeGuard([window]() {
        window->unref();
    });
    const QPointer<Tile> self(this);
    const auto context = assignmentContext(window);
    auto preparation = window->cancelTransientRequestForAssignment();
    if (preparation.outcome == Window::AssignmentStepOutcome::Superseded || !self) {
        return false;
    }
    if (preparation.outcome == Window::AssignmentStepOutcome::AppliedCurrent) {
        if (!context()) {
            // The cancellation's callbacks changed the destination's context: the operation does
            // not capture that changed state as fresh.
            return false;
        }
        const auto step = manageForAssignment(window, *preparation.checkpoint);
        if (step.outcome == Window::AssignmentStepOutcome::AppliedCurrent) {
            return true;
        }
        if (step.outcome == Window::AssignmentStepOutcome::Superseded) {
            return false;
        }
        return manageLegacy(window);
    }
    // Refused for exhaustion before the stamp: the legacy cancellation keeps today's behaviour at
    // that edge. This is a legacy exclusion, not a guarded continuation.
    window->cancelTransientRequest();
    return self && manageLegacy(window);
}

bool Tile::manageLegacy(Window *window)
{
    // The cancellation's callbacks ran before this remainder: the same-window no-op rule applies
    // at its entry, and the desktop check is the legacy body's own.
    if (m_windows.contains(window)) {
        window->noteTileMembershipChanged();
        return true;
    }
    if (!window->isOnDesktop(m_desktop)) {
        return false;
    }

    // There can be only one window owner per root tile, so make it forget
    // if anybody else had the association
    const QPointer<Tile> self(this);
    bool evacuated = false;
    const auto evacuate = [&evacuated, window](Tile *tile) {
        if (tile->remove(window)) {
            evacuated = true;
        }
    };

    const auto outputs = workspace()->outputs();
    for (LogicalOutput *output : outputs) {
        if (!self) {
            return false;
        }
        if (TileManager *manager = workspace()->tileManager(output)) {
            if (Tile *rootTile = manager->rootTile(m_desktop)) {
                rootTile->visitDescendants(evacuate);
            }
            if (!self) {
                return false;
            }
            if (Tile *rootTile = manager->quickRootTile(m_desktop)) {
                rootTile->visitDescendants(evacuate);
            }
        }
    }
    if (!self || window->isDeleted()) {
        return false;
    }

    add(window);
    if (!self || window->isDeleted()) {
        return false;
    }

    // We can actually manage the window geometry if our desktop is current
    // or if our desktop is the only desktop the window is in
    if (isActive()) {
        window->requestTile(this);
    } else if (evacuated) {
        window->requestTile(nullptr);
    }

    return true;
}

bool Tile::releaseTransientWindow(Window *)
{
    return false;
}

bool Tile::unmanage(Window *window)
{
    if (isTransient()) {
        return releaseTransientWindow(window);
    }
    if (!window || !m_windows.contains(window)) {
        // The legacy miss: a membership-only stamp, never a cancellation; a null argument stays a
        // plain miss.
        if (window) {
            window->noteTileMembershipChanged();
        }
        return false;
    }
    if (window->isDeleted()) {
        // Nothing can continue from a deleted window (its qualified cancellation is stale by
        // design), but a dead member must still be released: the legacy membership-only removal,
        // on which the workspace's removal notification relies. No cancellation, no guarded step.
        return unmanageLegacy(window);
    }
    window->ref();
    const auto lifetime = qScopeGuard([window]() {
        window->unref();
    });
    const QPointer<Tile> self(this);
    auto preparation = window->cancelTransientRequestForAssignment();
    if (preparation.outcome == Window::AssignmentStepOutcome::Superseded || !self) {
        return false;
    }
    if (preparation.outcome == Window::AssignmentStepOutcome::AppliedCurrent) {
        if (!m_windows.contains(window)) {
            // The cancellation's callbacks removed the membership: newer intent, nothing to do here.
            return false;
        }
        const auto step = unmanageForAssignment(window, *preparation.checkpoint);
        if (step.outcome == Window::AssignmentStepOutcome::AppliedCurrent) {
            return true;
        }
        if (step.outcome == Window::AssignmentStepOutcome::Superseded) {
            return false;
        }
        return unmanageLegacy(window);
    }
    window->cancelTransientRequest();
    return self && unmanageLegacy(window);
}

bool Tile::unmanageLegacy(Window *window)
{
    const QPointer<Tile> self(this);
    if (!remove(window)) {
        // Nothing to remove: still newer same-window intent for any older operation (conservative
        // rule); a transient target above keeps its refusal contract instead. A null argument
        // (reachable from scripting) stays a plain miss.
        if (window) {
            window->noteTileMembershipChanged();
        }
        return false;
    }

    if (self && window && !window->isDeleted() && window->requestedTile() == this) {
        window->requestTile(nullptr);
    }

    if (canBeRemovedOnEmpty()) {
        remove();
    }

    return true;
}

void Tile::forget(Window *window)
{
    if (isTransient()) {
        releaseTransientWindow(window);
        return;
    }
    if (!window || !m_windows.contains(window)) {
        if (window) {
            window->noteTileMembershipChanged();
        }
        return;
    }
    if (window->isDeleted()) {
        forgetLegacy(window);
        return;
    }
    window->ref();
    const auto lifetime = qScopeGuard([window]() {
        window->unref();
    });
    const QPointer<Tile> self(this);
    auto preparation = window->cancelTransientRequestForAssignment();
    if (preparation.outcome == Window::AssignmentStepOutcome::Superseded || !self) {
        return;
    }
    if (preparation.outcome == Window::AssignmentStepOutcome::AppliedCurrent) {
        if (!m_windows.contains(window)) {
            return;
        }
        if (forgetForAssignment(window, *preparation.checkpoint).outcome != Window::AssignmentStepOutcome::Refused) {
            return;
        }
        forgetLegacy(window);
        return;
    }
    window->cancelTransientRequest();
    if (self) {
        forgetLegacy(window);
    }
}

void Tile::forgetLegacy(Window *window)
{
    if (remove(window)) {
        window->forgetTile(this);

        if (canBeRemovedOnEmpty()) {
            remove();
        }
    } else if (window) {
        window->noteTileMembershipChanged();
    }
}

void Tile::add(Window *window)
{
    Q_ASSERT(!m_windows.contains(window));
    m_windows.append(window);
    // Recorded before the notification, so a checkpoint taken by a guarded caller after the write
    // and before the callbacks sees this change as its own and any later one as foreign.
    window->noteTileMembershipChanged();

    const QPointer<Tile> self(this);
    Q_EMIT windowAdded(window);
    if (self) {
        Q_EMIT windowsChanged();
    }
}

bool Tile::remove(Window *window)
{
    if (!m_windows.removeOne(window)) {
        // An internal miss (an evacuation that found nothing) records nothing.
        return false;
    }
    window->noteTileMembershipChanged();

    const QPointer<Tile> self(this);
    Q_EMIT windowRemoved(window);
    if (self) {
        Q_EMIT windowsChanged();
    }
    return true;
}

QList<KWin::Window *> Tile::windows() const
{
    return m_windows;
}

Tile *Tile::createChildAt(int position)
{
    if (isTransient() || !m_tiling) {
        return nullptr;
    }
    QPointer<Tile> child = new Tile(m_tiling, this);
    connect(child, &Tile::layoutModified, this, &Tile::layoutModified);
    insertChild(position, child);
    return child.data();
}

Tile *Tile::createChildAt(const RectF &relativeGeometry, LayoutDirection direction, int position)
{
    if (isTransient() || !m_tiling) {
        return nullptr;
    }
    QPointer<Tile> child = new Tile(m_tiling, this);
    connect(child, &Tile::layoutModified, this, &Tile::layoutModified);

    if (!relativeGeometry.isEmpty() && !m_relativeGeometry.isEmpty()) {
        child->setCoverage(
            QSizeF(relativeGeometry.width() / m_relativeGeometry.width(),
                   relativeGeometry.height() / m_relativeGeometry.height()));
    }

    child->setRelativeGeometry(relativeGeometry);
    if (!child) {
        return nullptr;
    }
    child->setLayoutDirection(direction);
    if (!child) {
        return nullptr;
    }

    insertChild(position, child);
    return child.data();
}

bool Tile::destinationIsLive() const
{
    // The teardown flag is set only by the manager's destructor: a live destination is validated
    // against the workspace's current outputs and desktops.
    return m_tiling && !m_tiling->tearingDown() && m_tiling->output() && workspace()->outputs().contains(m_tiling->output())
        && m_desktop && VirtualDesktopManager::self()->desktops().contains(m_desktop);
}

Window::AssignmentStepResult Tile::membershipNoOp(Window *window, Window::OwnedProvenance owned) const
{
    // An operation-owned no-op: nothing written, no stamp (the public entry stamps), a fresh
    // checkpoint, the incoming provenance preserved.
    Window::AssignmentStepResult result;
    result.owned = std::move(owned);
    result.checkpoint = window->makeTileAssignmentCheckpoint();
    if (window->assignmentResultIsCurrent(result)) {
        result.outcome = Window::AssignmentStepOutcome::AppliedCurrent;
    } else {
        result.outcome = Window::AssignmentStepOutcome::Superseded;
        result.checkpoint.reset();
    }
    return result;
}

std::function<bool()> Tile::assignmentContext(Window *window) const
{
    const QPointer<const Tile> self(this);
    const QPointer<TileManager> manager(m_tiling);
    const QPointer<VirtualDesktop> desktop(m_desktop);
    const QPointer<Tile> parent(m_parentTile);
    const bool hadParent = m_parentTile;
    const bool active = isActive();
    const RectF target = windowGeometry();
    const QPointer<Window> guarded(window);
    const QList<VirtualDesktop *> desktops = window->desktops();
    return [self, manager, desktop, parent, hadParent, active, target, guarded, desktops]() {
        return self && manager && desktop && guarded && !guarded->isDeleted() && self->m_tiling == manager && self->m_desktop == desktop
            && self->destinationIsLive() && (!hadParent || parent) && self->m_parentTile == parent.data() && self->isActive() == active
            && self->windowGeometry() == target && guarded->desktops() == desktops;
    };
}

void Tile::removeForAssignment(Window *window, std::unique_ptr<TileAssignmentFence> &checkpoint, const std::function<bool()> &current)
{
    // The guarded removal: the write and its revision, the checkpoint sealing them, then the two
    // notifications as the write's obligation, the second only while the operation's complete
    // currentness (the caller's context, provenance and the checkpoint just taken) still holds.
    m_windows.removeOne(window);
    window->noteTileMembershipChanged();
    checkpoint = window->makeTileAssignmentCheckpoint();
    const QPointer<Tile> self(this);
    Q_EMIT windowRemoved(window);
    if (self && current()) {
        Q_EMIT windowsChanged();
    }
}

Window::AssignmentStepResult Tile::manageForAssignment(Window *window, const TileAssignmentFence &before, Window::OwnedProvenance owned, quint64 reserve)
{
    using Outcome = Window::AssignmentStepOutcome;
    Window::AssignmentStepResult result;
    if (!window) {
        return result;
    }
    if (!before.isCurrentFor(*window) || !window->ownedProvenanceIsCurrent(owned)) {
        result.outcome = Outcome::Superseded;
        return result;
    }
    // Mutation-free rejections, the backend first: a backend without guarded geometry requests has
    // no guarded membership step; X11, whose protocol state commits immediately, supports them
    // where that commit can happen (a managed window whose geometry updates are not blocked).
    if (isTransient() || !window->supportsAssignmentGeometryRequest() || !window->isResizable() || window->isAppletPopup()
        || !window->isOnDesktop(m_desktop) || !destinationIsLive()) {
        return result;
    }
    if (m_windows.contains(window)) {
        return membershipNoOp(window, std::move(owned));
    }
    // The worklist, collected without callbacks: every tile of this desktop across outputs that
    // holds the window, with its manager and desktop captured. Source outputs need not stay
    // registered; the destination must.
    struct Source
    {
        QPointer<Tile> tile;
        QPointer<TileManager> manager;
        QPointer<VirtualDesktop> desktop;
    };
    QList<Source> sources;
    const auto outputs = workspace()->outputs();
    for (LogicalOutput *output : outputs) {
        TileManager *manager = workspace()->tileManager(output);
        if (!manager) {
            continue;
        }
        for (Tile *root : {static_cast<Tile *>(manager->rootTile(m_desktop)), static_cast<Tile *>(manager->quickRootTile(m_desktop))}) {
            if (root) {
                root->visitDescendants([&sources, window](Tile *tile) {
                    if (tile->m_windows.contains(window)) {
                        sources.append(Source{tile, tile->m_tiling, tile->m_desktop});
                    }
                });
            }
        }
    }
    const bool active = isActive();
    const bool evacuates = !sources.isEmpty();
    // The follow-up's read-only preflight before any mutation: the association when this desktop
    // is active, the null association when an inactive one evacuates; and this step's own
    // membership headroom, one increment per removal and one for the addition, plus the caller's
    // reserved follow-up.
    if ((active && !window->canRequestTileForAssignment(this)) || (!active && evacuates && !window->canRequestTileForAssignment(nullptr))) {
        return result;
    }
    Q_ASSERT(reserve <= 1);
    const quint64 increments = quint64(sources.size()) + 1 + std::min<quint64>(reserve, 1);
    if (window->m_tileMembershipChange >= std::numeric_limits<quint64>::max() - increments) {
        return result;
    }
    // The frozen context as a predicate (the Window retained): composed into every continuation
    // of this step together with the incoming provenance and the current checkpoint, and chained
    // into the provenance the association step receives and returns, so its own callbacks are held
    // to the same context.
    window->ref();
    const auto lifetime = qScopeGuard([window]() {
        window->unref();
    });
    const QPointer<Tile> self(this);
    const auto context = assignmentContext(window);
    const Window::OwnedProvenance chained = owned.withConstraint(context);
    std::unique_ptr<TileAssignmentFence> checkpoint = window->makeTileAssignmentCheckpoint();
    const auto current = [&]() {
        return window->ownedProvenanceIsCurrent(chained) && checkpoint && checkpoint->isCurrentFor(*window);
    };
    for (const Source &source : std::as_const(sources)) {
        if (!current()) {
            result.outcome = Outcome::Superseded;
            return result;
        }
        if (!source.tile || !source.tile->m_windows.contains(window)) {
            // Gone or emptied while the checkpoint still validates: this window's membership did
            // not change there (a destroyed source that held it would have changed it).
            continue;
        }
        if (source.tile->m_tiling != source.manager || source.tile->m_desktop != source.desktop) {
            // A source moved to another manager or desktop is foreign context, not a miss.
            result.outcome = Outcome::Superseded;
            return result;
        }
        source.tile->removeForAssignment(window, checkpoint, current);
    }
    if (!current()) {
        result.outcome = Outcome::Superseded;
        return result;
    }
    // The addition, sealed by its own checkpoint, its notifications as its obligation (the second
    // only while the complete currentness holds).
    m_windows.append(window);
    window->noteTileMembershipChanged();
    checkpoint = window->makeTileAssignmentCheckpoint();
    Q_EMIT windowAdded(window);
    if (self && current()) {
        Q_EMIT windowsChanged();
    }
    if (!current()) {
        result.outcome = Outcome::Superseded;
        return result;
    }
    if (active || evacuates) {
        // The association step chaining the last checkpoint under the chained provenance; its
        // refusal after this step's mutations is this step's supersession, never a fallback.
        auto step = window->requestTileForAssignment(active ? this : nullptr, *checkpoint, chained);
        if (step.outcome != Outcome::AppliedCurrent) {
            result.outcome = Outcome::Superseded;
            return result;
        }
        return step;
    }
    result.owned = chained;
    result.checkpoint = std::move(checkpoint);
    if (window->assignmentResultIsCurrent(result)) {
        result.outcome = Outcome::AppliedCurrent;
    } else {
        result.outcome = Outcome::Superseded;
        result.checkpoint.reset();
    }
    return result;
}

Window::AssignmentStepResult Tile::unmanageForAssignment(Window *window, const TileAssignmentFence &before, Window::OwnedProvenance owned)
{
    using Outcome = Window::AssignmentStepOutcome;
    Window::AssignmentStepResult result;
    if (!window) {
        return result;
    }
    if (!before.isCurrentFor(*window) || !window->ownedProvenanceIsCurrent(owned)) {
        result.outcome = Outcome::Superseded;
        return result;
    }
    // A source need not be on a registered output; it must not be tearing down.
    if (isTransient() || !window->supportsAssignmentGeometryRequest() || !m_tiling || m_tiling->tearingDown()) {
        return result;
    }
    if (!m_windows.contains(window)) {
        return membershipNoOp(window, std::move(owned));
    }
    // The follow-up preflighted before the removal: the null association when this is the
    // requested tile; and one membership increment.
    const bool clears = window->requestedTile() == this;
    if ((clears && !window->canRequestTileForAssignment(nullptr))
        || window->m_tileMembershipChange >= std::numeric_limits<quint64>::max() - 1) {
        return result;
    }
    window->ref();
    const auto lifetime = qScopeGuard([window]() {
        window->unref();
    });
    const QPointer<Tile> self(this);
    std::unique_ptr<TileAssignmentFence> checkpoint = window->makeTileAssignmentCheckpoint();
    const auto current = [&]() {
        return self && !window->isDeleted() && window->ownedProvenanceIsCurrent(owned) && checkpoint && checkpoint->isCurrentFor(*window);
    };
    removeForAssignment(window, checkpoint, current);
    if (!current()) {
        result.outcome = Outcome::Superseded;
        return result;
    }
    if (clears) {
        auto step = window->requestTileForAssignment(nullptr, *checkpoint, owned);
        if (step.outcome != Outcome::AppliedCurrent) {
            result.outcome = Outcome::Superseded;
            return result;
        }
        return step;
    }
    result.owned = std::move(owned);
    result.checkpoint = std::move(checkpoint);
    if (window->assignmentResultIsCurrent(result)) {
        result.outcome = Outcome::AppliedCurrent;
    } else {
        result.outcome = Outcome::Superseded;
        result.checkpoint.reset();
    }
    return result;
}

Window::AssignmentStepResult Tile::forgetForAssignment(Window *window, const TileAssignmentFence &before, Window::OwnedProvenance owned)
{
    using Outcome = Window::AssignmentStepOutcome;
    Window::AssignmentStepResult result;
    if (!window) {
        return result;
    }
    if (!before.isCurrentFor(*window) || !window->ownedProvenanceIsCurrent(owned)) {
        result.outcome = Outcome::Superseded;
        return result;
    }
    if (isTransient() || !window->supportsAssignmentGeometryRequest() || !m_tiling || m_tiling->tearingDown()) {
        return result;
    }
    if (!m_windows.contains(window)) {
        return membershipNoOp(window, std::move(owned));
    }
    // The forget step's own refusals, preflighted before the removal; and one membership increment.
    if (!window->canForgetTileForAssignment() || window->m_tileMembershipChange >= std::numeric_limits<quint64>::max() - 1) {
        return result;
    }
    window->ref();
    const auto lifetime = qScopeGuard([window]() {
        window->unref();
    });
    const QPointer<Tile> self(this);
    std::unique_ptr<TileAssignmentFence> checkpoint = window->makeTileAssignmentCheckpoint();
    const auto current = [&]() {
        return self && !window->isDeleted() && window->ownedProvenanceIsCurrent(owned) && checkpoint && checkpoint->isCurrentFor(*window);
    };
    removeForAssignment(window, checkpoint, current);
    if (!current()) {
        result.outcome = Outcome::Superseded;
        return result;
    }
    auto step = window->forgetTileForAssignment(this, *checkpoint, owned);
    if (step.outcome != Outcome::AppliedCurrent) {
        result.outcome = Outcome::Superseded;
        return result;
    }
    return step;
}

void Tile::insertChild(int position, Tile *item)
{
    Q_ASSERT(position >= 0);
    if (!item) {
        return;
    }
    const QPointer<Tile> self(this);
    const QPointer<Tile> guardedItem(item);
    Q_EMIT aboutToInsertChildTile(item, position);
    if (!self || !guardedItem) {
        return;
    }

    item->m_parentTile = this;
    item->setParent(this);

    m_children.insert(std::clamp<qsizetype>(position, 0, m_children.length()), item);

    Q_EMIT childTileInserted();
    if (self) {
        Q_EMIT childTilesChanged();
    }
}

void Tile::removeChild(Tile *child)
{
    if (!child) {
        return;
    }
    const QPointer<Tile> self(this);
    const QPointer<Tile> guardedChild(child);
    Q_EMIT aboutToRemoveChildTile(child);
    if (!self) {
        return;
    }

    m_children.removeAll(child);

    Q_EMIT childTileRemoved();
    if (self) {
        Q_EMIT childTilesChanged();
    }

    if (guardedChild) {
        guardedChild->m_parentTile = nullptr;
    }
}

void Tile::remove()
{
    if (isTransient() || !m_parentTile || m_parentTile->isTransient()) {
        return;
    }

    auto *prev = previousSibling();
    auto *next = nextSibling();

    const QPointer<Tile> parentTile(m_parentTile);
    m_parentTile->removeChild(this);
    m_parentTile = nullptr;

    if (parentTile) {
        if (parentTile->layoutDirection() == LayoutDirection::Horizontal) {
            if (prev && next) {
                prev->m_coverage.rwidth() += m_coverage.width() / 2;
                next->m_coverage.rwidth() += m_coverage.width() / 2;
            } else if (prev) {
                prev->m_coverage.rwidth() += m_coverage.width();
            } else if (next) {
                next->m_coverage.rwidth() += m_coverage.width();
            }
        } else if (parentTile->layoutDirection() == LayoutDirection::Vertical) {
            if (prev && next) {
                prev->m_coverage.rheight() += m_coverage.height() / 2;
                next->m_coverage.rheight() += m_coverage.height() / 2;
            } else if (prev) {
                prev->m_coverage.rheight() += m_coverage.height();
            } else if (next) {
                next->m_coverage.rheight() += m_coverage.height();
            }
        }

        parentTile->arrange();

        // On linear layouts remove the last one and promote the layout as leaf
        if (!parentTile->isRoot() && parentTile->childCount() == 1) {
            auto *lastTile = parentTile->childTile(0);
            if (lastTile->childCount() == 0) {
                lastTile->remove();
            }
        }
    }

    visitDescendants([this](Tile *tile) {
        QList<QPointer<Window>> windows;
        const auto currentWindows = tile->windows();
        windows.reserve(currentWindows.size());
        for (Window *window : currentWindows) {
            windows.append(window);
        }
        for (const QPointer<Window> &window : std::as_const(windows)) {
            if (!window || window->isDeleted() || !m_tiling) {
                continue;
            }
            if (RootTile *root = m_tiling->rootTile(m_desktop)) {
                if (Tile *target = root->pick(window->moveResizeGeometry().center())) {
                    target->manage(window);
                }
            }
        }
    });

    deleteLater(); // not using "delete this" because QQmlEngine will crash

    if (parentTile && parentTile->canBeRemovedOnEmpty()) {
        parentTile->remove();
    }
}

QList<Tile *> Tile::split(LayoutDirection newDirection, SplitOption option)
{
    if (isTransient() || (m_parentTile && m_parentTile->isTransient()) || !m_tiling) {
        return {};
    }
    Q_ASSERT(m_children.isEmpty());

    QList<Tile *> splitTiles;

    if (m_parentTile && m_parentTile->layoutDirection() == newDirection) {
        const int referenceIndex = m_parentTile->childTiles().indexOf(this);

        if (option == SplitOption::MoveWindowsToFirstChild) {
            splitTiles << this;
            splitTiles << m_parentTile->createChildAt(referenceIndex + 1);
        } else {
            splitTiles << m_parentTile->createChildAt(referenceIndex);
            splitTiles << this;
        }

        if (newDirection == LayoutDirection::Horizontal) {
            const qreal coverage = splitTiles[0]->m_coverage.width() / 2;
            splitTiles[0]->m_coverage.rwidth() = coverage;
            splitTiles[1]->m_coverage.rwidth() = coverage;
        } else {
            const qreal coverage = splitTiles[0]->m_coverage.height() / 2;
            splitTiles[0]->m_coverage.rheight() = coverage;
            splitTiles[1]->m_coverage.rheight() = coverage;
        }

        m_parentTile->arrange();
    } else {
        setLayoutDirection(newDirection);

        splitTiles << createChildAt(childCount());
        splitTiles << createChildAt(childCount());
        arrange();

        QList<QPointer<Window>> windows;
        windows.reserve(m_windows.size());
        for (Window *window : std::as_const(m_windows)) {
            windows.append(window);
        }
        for (const QPointer<Window> &window : std::as_const(windows)) {
            if (!window || window->isDeleted()) {
                continue;
            }
            Tile *tile = option == SplitOption::MoveWindowsToFirstChild ? splitTiles[0] : splitTiles[1];
            if (tile) {
                tile->manage(window);
            }
        }
    }

    return splitTiles;
}

QList<Tile *> Tile::childTiles() const
{
    return m_children;
}

Tile *Tile::childTile(int row)
{
    if (row < 0 || row >= m_children.size()) {
        return nullptr;
    }
    return m_children.value(row);
}

int Tile::childCount() const
{
    return m_children.count();
}

Tile *Tile::parentTile() const
{
    return m_parentTile;
}

void Tile::visitDescendants(std::function<void(Tile *child)> callback)
{
    const QPointer<Tile> self(this);
    callback(this);
    if (!self) {
        return;
    }
    QList<QPointer<Tile>> children;
    children.reserve(m_children.size());
    for (Tile *child : std::as_const(m_children)) {
        children.append(child);
    }
    for (const QPointer<Tile> &child : std::as_const(children)) {
        if (child) {
            child->visitDescendants(callback);
        }
    }
}

int Tile::row() const
{
    if (m_parentTile) {
        return m_parentTile->m_children.indexOf(this);
    }

    return -1;
}

Tile *Tile::nextSibling() const
{
    const int r = row();
    if (!m_parentTile || row() >= m_parentTile->childCount() - 1) {
        return nullptr;
    } else {
        return m_parentTile->childTiles()[r + 1];
    }
}

Tile *Tile::previousSibling() const
{
    const int r = row();
    if (r <= 0 || !m_parentTile) {
        return nullptr;
    } else {
        return m_parentTile->childTiles().at(r - 1);
    }
}

void Tile::upgradeLayout(LayoutDirection dir)
{
    if (isTransient() || (m_parentTile && m_parentTile->isTransient()) || m_layoutDirection == dir) {
        return;
    }

    if (!m_children.isEmpty()) {
        const auto children = m_children;

        Tile *newParent = createChildAt(childCount());
        newParent->setRelativeGeometry(relativeGeometry());
        newParent->setCoverage(QSizeF(1, 1));
        newParent->setLayoutDirection(layoutDirection());

        for (Tile *child : children) {
            removeChild(child);
            newParent->insertChild(newParent->childCount(), child);
        }
    }

    setLayoutDirection(dir);
}

void Tile::setLayoutDirection(LayoutDirection dir)
{
    if (isTransient() || m_layoutDirection == dir) {
        return;
    }

    m_layoutDirection = dir;
    Q_EMIT layoutDirectionChanged(dir);
}

Tile::LayoutDirection Tile::layoutDirection() const
{
    return m_layoutDirection;
}

Tile *Tile::nextTileAt(Qt::Edge edge) const
{
    if (!m_parentTile) {
        return nullptr;
    }

    Tile *sibling = nullptr;

    const int index = row();
    int layoutRows;
    int layoutColumns;
    switch (m_parentTile->layoutDirection()) {
    case LayoutDirection::Vertical:
        layoutRows = std::max(1, m_parentTile->childCount());
        layoutColumns = 1;
        break;
    case LayoutDirection::Horizontal:
    default:
        layoutColumns = std::max(1, m_parentTile->childCount());
        layoutRows = 1;
        break;
    }
    int row = index / layoutColumns;
    int column = index % layoutColumns;

    switch (edge) {
    case Qt::LeftEdge:
        if (column > 0) {
            sibling = previousSibling();
        }
        break;
    case Qt::TopEdge:
        if (row > 0) {
            sibling = m_parentTile->childTiles()[layoutColumns * (row - 1) + column];
        }
        break;
    case Qt::RightEdge:
        if (column < layoutColumns - 1) {
            sibling = nextSibling();
        }
        break;
    case Qt::BottomEdge:
        if (row < layoutRows - 1) {
            const int newIndex = layoutColumns * (row + 1) + column;
            if (newIndex < m_parentTile->childCount()) {
                sibling = m_parentTile->childTiles()[newIndex];
            }
        }
        break;
    }

    if (sibling) {
        return sibling;
    } else {
        return m_parentTile->nextTileAt(edge);
    }
}

Tile *Tile::nextNonLayoutTileAt(Qt::Edge edge) const
{
    auto tile = nextTileAt(edge);
    // Loop through the tiles until we find a child tile that is not a layout
    while (tile && tile->isLayout()) {
        tile = tile->childTiles().first();
    }
    return tile;
}

Tile *Tile::tileForWindow(Window *window)
{
    if (m_windows.contains(window)) {
        return this;
    }

    for (Tile *tile : std::as_const(m_children)) {
        if (Tile *needle = tile->tileForWindow(window)) {
            return needle;
        }
    }

    return nullptr;
}

Tile *Tile::pick(const QPointF &point) const
{
    qreal score = std::numeric_limits<qreal>::max();
    Tile *tile = nullptr;

    pick(point, tile, score);
    return tile;
}

bool Tile::pick(const QPointF &point, Tile *&bestTile, qreal &bestScore) const
{
    for (Tile *childTile : m_children) {
        const RectF geometry = childTile->absoluteGeometry();
        if (!geometry.contains(point)) {
            continue;
        }

        if (childTile->isLayout()) {
            if (childTile->pick(point, bestTile, bestScore)) {
                return true;
            }
        } else {
            bestTile = childTile;
            bestScore = 0;
            return true;
        }
    }

    for (Tile *childTile : m_children) {
        if (childTile->isLayout()) {
            childTile->pick(point, bestTile, bestScore);
        } else {
            const RectF geometry = childTile->absoluteGeometry();
            const QPointF closestPoint(std::clamp(point.x(), geometry.left(), geometry.right()),
                                       std::clamp(point.y(), geometry.top(), geometry.bottom()));
            const qreal score = (closestPoint - point).manhattanLength();
            if (!bestScore || score < bestScore) {
                bestTile = childTile;
                bestScore = score;
            }
        }
    }

    return false;
}

Tile *Tile::pick(qreal x, qreal y) const
{
    return pick(QPointF(x, y));
}

RootTile::RootTile(TileManager *tiling, VirtualDesktop *desktop)
    : Tile(tiling, nullptr)
{
    m_desktop = desktop;
    setParent(tiling);
    setRelativeGeometry({0, 0, 1, 1});
    setCoverage({1, 1});
}

QSizeF Tile::coverage() const
{
    return m_coverage;
}

void Tile::setCoverage(const QSizeF &size)
{
    if (isTransient()) {
        return;
    }
    m_coverage = size;
}

qreal Tile::minWidthInPixels() const
{
    qreal minWidth = 100;
    for (Window *window : std::as_const(m_windows)) {
        minWidth = std::max(minWidth, window->minSize().width() + 2 * m_padding);
    }
    return minWidth;
}

qreal Tile::minHeightInPixels() const
{
    qreal minHeight = 50;
    for (Window *window : std::as_const(m_windows)) {
        minHeight = std::max(minHeight, window->minSize().height() + 2 * m_padding);
    }
    return minHeight;
}

bool Tile::isPersistent() const
{
    return m_persistent;
}

void Tile::setPersistent(bool persistent)
{
    if (isTransient()) {
        return;
    }
    m_persistent = persistent;
}

RectF TileOperation::outline() const
{
    return tile->windowGeometry();
}

void TileOperation::apply(Window *window)
{
    tile->manage(window);
}

RectF InsertTileOperation::outline() const
{
    const Tile *anchorTile = reference->layoutReference(direction);
    if (!anchorTile) {
        anchorTile = reference->rootTile();
    }

    bool first = true;
    bool last = true;
    if (anchorTile && !anchorTile->isRoot()) {
        const auto siblingTiles = anchorTile->parentTile()->childTiles();
        const int anchorIndex = siblingTiles.indexOf(anchorTile);

        first = anchorIndex == 0;
        last = anchorIndex == siblingTiles.size() - 1;
    }

    const RectF anchorRect = anchorTile->windowGeometry();
    const qreal padding = anchorTile->padding();
    const qreal threshold = siblingThresholdInPixels - padding / 2;

    if (direction == Tile::LayoutDirection::Horizontal) {
        if (insertionPoint == TileInsertionPoint::Before) {
            if (!first) {
                return RectF(QPointF(anchorRect.left() - threshold - padding, anchorRect.top()),
                             QPointF(anchorRect.left() + threshold, anchorRect.bottom()));
            } else {
                return RectF(QPointF(anchorRect.left(), anchorRect.top()),
                             QPointF(anchorRect.left() + threshold, anchorRect.bottom()));
            }
        } else {
            if (!last) {
                return RectF(QPointF(anchorRect.right() - threshold, anchorRect.top()),
                             QPointF(anchorRect.right() + threshold + padding, anchorRect.bottom()));
            } else {
                return RectF(QPointF(anchorRect.right() - threshold, anchorRect.top()),
                             QPointF(anchorRect.right(), anchorRect.bottom()));
            }
        }
    } else {
        if (insertionPoint == TileInsertionPoint::Before) {
            if (!first) {
                return RectF(QPointF(anchorRect.left(), anchorRect.top() - threshold - padding),
                             QPointF(anchorRect.right(), anchorRect.top() + threshold));
            } else {
                return RectF(QPointF(anchorRect.left(), anchorRect.top()),
                             QPointF(anchorRect.right(), anchorRect.top() + threshold));
            }
        } else {
            if (!last) {
                return RectF(QPointF(anchorRect.left(), anchorRect.bottom() - threshold),
                             QPointF(anchorRect.right(), anchorRect.bottom() + threshold + padding));
            } else {
                return RectF(QPointF(anchorRect.left(), anchorRect.bottom() - threshold),
                             QPointF(anchorRect.right(), anchorRect.bottom()));
            }
        }
    }

    Q_UNREACHABLE_RETURN(RectF());
}

void InsertTileOperation::apply(Window *window)
{
    Tile *anchorTile = reference->layoutReference(direction);
    Tile *insertedTile = nullptr;

    if (!anchorTile) {
        Tile *rootTile = reference->rootTile();
        rootTile->upgradeLayout(direction);

        int position;
        if (insertionPoint == TileInsertionPoint::Before) {
            position = 0;
        } else {
            position = rootTile->childCount();
        }

        insertedTile = rootTile->createChildAt(position);
        rootTile->arrange();
    } else {
        Tile *layoutTile = anchorTile->parentTile();

        int position = layoutTile->childTiles().indexOf(anchorTile);
        if (insertionPoint == TileInsertionPoint::After) {
            position++;
        }

        insertedTile = layoutTile->createChildAt(position);
        layoutTile->arrange();
    }

    insertedTile->setPersistent(false);
    insertedTile->manage(window);
}

RectF SplitTileOperation::outline() const
{
    const RectF referenceRect = reference->windowGeometry();
    const qreal padding = reference->padding();
    const qreal previewFraction = 0.5;

    RectF outlineRect;
    if (direction == Tile::LayoutDirection::Horizontal) {
        outlineRect = RectF(0, referenceRect.top(), referenceRect.width() * previewFraction - (1 - previewFraction) * padding, referenceRect.height());
        if (insertionPoint == TileInsertionPoint::Before) {
            outlineRect.moveLeft(referenceRect.left());
        } else {
            outlineRect.moveRight(referenceRect.right());
        }
    } else {
        outlineRect = RectF(referenceRect.left(), 0, referenceRect.width(), referenceRect.height() * previewFraction - (1 - previewFraction) * padding);
        if (insertionPoint == TileInsertionPoint::Before) {
            outlineRect.moveTop(referenceRect.top());
        } else {
            outlineRect.moveBottom(referenceRect.bottom());
        }
    }

    return outlineRect;
}

void SplitTileOperation::apply(Window *window)
{
    QList<Tile *> splitTiles;
    if (insertionPoint == TileInsertionPoint::Before) {
        splitTiles = reference->split(direction, Tile::SplitOption::MoveWindowsToSecondChild);
        splitTiles[0]->manage(window);
    } else {
        splitTiles = reference->split(direction, Tile::SplitOption::MoveWindowsToFirstChild);
        splitTiles[1]->manage(window);
    }

    for (Tile *tile : std::as_const(splitTiles)) {
        if (tile != reference) {
            tile->setPersistent(false);
        }
    }
}

RectF InteractiveTileOperation::outline() const
{
    if (const auto tileOperation = std::get_if<TileOperation>(this)) {
        return tileOperation->outline();
    } else if (const auto insertOperation = std::get_if<InsertTileOperation>(this)) {
        return insertOperation->outline();
    } else if (const auto splitOperation = std::get_if<SplitTileOperation>(this)) {
        return splitOperation->outline();
    }

    Q_UNREACHABLE_RETURN(RectF());
}

void InteractiveTileOperation::apply(Window *window)
{
    if (const auto tileOperation = std::get_if<TileOperation>(this)) {
        tileOperation->apply(window);
    } else if (const auto insertOperation = std::get_if<InsertTileOperation>(this)) {
        insertOperation->apply(window);
    } else if (const auto splitOperation = std::get_if<SplitTileOperation>(this)) {
        splitOperation->apply(window);
    }
}

std::optional<InteractiveTileOperation> RootTile::interactiveTile(const Window *window, const QPointF &point) const
{
    Tile *tile = pick(point);
    if (!tile) {
        return std::nullopt;
    }

    if (tile->windows().isEmpty()) {
        return TileOperation {
            .tile = tile,
        };
    }

    const RectF tileRect = tile->absoluteGeometry();

    const qreal fractionX = (point.x() - tileRect.left()) / tileRect.width();
    const qreal fractionY = (point.y() - tileRect.top()) / tileRect.height();

    const qreal siblingThresholdFractionX = siblingThresholdInPixels / tileRect.width();
    const qreal siblingThresholdFractionY = siblingThresholdInPixels / tileRect.height();

    if (fractionX >= splitThresholdFraction && fractionX < (1 - splitThresholdFraction) &&
        fractionY >= splitThresholdFraction && fractionY < (1 - splitThresholdFraction)) {
        return TileOperation {
            .tile = tile,
        };
    }

    if (fractionX < siblingThresholdFractionX) {
        return InsertTileOperation {
            .reference = tile,
            .direction = LayoutDirection::Horizontal,
            .insertionPoint = TileInsertionPoint::Before,
        };
    } else if (fractionX < splitThresholdFraction) {
        return SplitTileOperation {
            .reference = tile,
            .direction = LayoutDirection::Horizontal,
            .insertionPoint = TileInsertionPoint::Before,
        };
    }

    if (fractionX >= 1 - siblingThresholdFractionX) {
        return InsertTileOperation {
            .reference = tile,
            .direction = LayoutDirection::Horizontal,
            .insertionPoint = TileInsertionPoint::After,
        };
    } else if (fractionX >= 1 - splitThresholdFraction) {
        return SplitTileOperation {
            .reference = tile,
            .direction = LayoutDirection::Horizontal,
            .insertionPoint = TileInsertionPoint::After,
        };
    }

    if (fractionY < siblingThresholdFractionY) {
        return InsertTileOperation {
            .reference = tile,
            .direction = LayoutDirection::Vertical,
            .insertionPoint = TileInsertionPoint::Before,
        };
    } else if (fractionY < splitThresholdFraction) {
        return SplitTileOperation {
            .reference = tile,
            .direction = LayoutDirection::Vertical,
            .insertionPoint = TileInsertionPoint::Before,
        };
    }

    if (fractionY >= 1 - siblingThresholdFractionY) {
        return InsertTileOperation {
            .reference = tile,
            .direction = LayoutDirection::Vertical,
            .insertionPoint = TileInsertionPoint::After,
        };
    } else if (fractionY >= 1 - splitThresholdFraction) {
        return SplitTileOperation {
            .reference = tile,
            .direction = LayoutDirection::Vertical,
            .insertionPoint = TileInsertionPoint::After,
        };
    }

    return TileOperation {
        .tile = tile,
    };
}

} // namespace KWin

#include "moc_tile.cpp"
