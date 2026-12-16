/*
    SPDX-FileCopyrightText: 2026 Wisbendji Fimerlus <archledger236@gmail.com>
    SPDX-License-Identifier: GPL-2.0-or-later
*/

#include "transienttilecontroller.h"

#include "config-kwin.h"
#include "core/output.h"
#include "core/pixelgrid.h"
#include "tile.h"
#include "tilemanager.h"
#include "transientplacementwriter.h"
#include "virtualdesktops.h"
#include "wayland/surface.h"
#include "window.h"
#include "workspace.h"
#include "xdgshellwindow.h"

#if KWIN_BUILD_ACTIVITIES
#include "activities.h"
#endif

#include <QScopeGuard>
#include <QSet>

#include <algorithm>
#include <cmath>
#include <limits>

namespace KWin
{

static bool validContext(TileManager *manager, VirtualDesktop *desktop)
{
    return manager && desktop && !manager->tearingDown() && manager->output()
        && VirtualDesktopManager::self()->desktops().contains(desktop) && manager->rootTile(desktop);
}

class TransientTileController::Mutation
{
public:
    explicit Mutation(TransientTileController *controller)
        : m_controller(controller)
        , m_wasMutating(controller->m_mutating)
    {
        controller->m_mutating = true;
        captureTree();
    }

    ~Mutation()
    {
        // A signal may delete the controller while its operation is still on the stack.
        if (m_controller) {
            m_controller->m_mutating = m_wasMutating;
        }
    }

    void captureTree()
    {
        m_generation = m_controller->m_generation;
        m_root = m_controller->m_root;
        m_tile = m_controller->m_tile;
        m_manager = m_controller->m_manager;
        m_desktop = m_controller->m_desktop;
    }

    bool current(const TransientTile *tile) const;

private:
    Q_DISABLE_COPY_MOVE(Mutation)
    QPointer<TransientTileController> m_controller;
    QPointer<TransientTile> m_root;
    QPointer<TransientTile> m_tile;
    QPointer<TileManager> m_manager;
    QPointer<VirtualDesktop> m_desktop;
    quint64 m_generation = 0;
    bool m_wasMutating;
};

class TransientTile final : public Tile
{
public:
    TransientTile(TransientTileController *controller, TileManager *manager, VirtualDesktop *desktop, const RectF &geometry)
        : Tile(manager, nullptr, Type::Transient)
        , m_controller(controller)
    {
        m_desktop = desktop;
        m_relativeGeometry = geometry;
    }

    ~TransientTile() override
    {
        if (m_registration) {
            m_registration->destroying = true;
        }
        m_destroying = true;
        if (m_controller) {
            m_controller->nodeAboutToBeDestroyed(this);
        }
        Q_ASSERT(m_windows.isEmpty());
    }

private:
    friend class TransientTileController;

    bool releaseTransientWindow(Window *window) override
    {
        const auto controller = m_controller;
        if (!window || m_destroying || !controller || controller->m_shuttingDown
            || controller->m_tile != this || controller->m_window != window
            || !controller->m_membershipPublished || !m_windows.contains(window) || !controller->m_ownershipGeneration) {
            return false;
        }
        const QPointer<TransientTile> guard(this);
        const auto generation = controller->m_ownershipGeneration;
        controller->releaseWindow(window, generation);
        // Release reports removal even when native restoration or close cleanup is pending.
        return !guard || !guard->m_windows.contains(window);
    }

    bool addMember(Window *window)
    {
        if (m_destroying || !m_windows.isEmpty()) {
            return false;
        }
        m_windows.append(window);
        return true;
    }

    void removeMember(Window *window)
    {
        m_windows.removeAll(window);
    }

    // The predicate is the admission's own continuation (its checkpoint sealed after the
    // membership was recorded and before this first notification, its provenance the admission's
    // currentness), evaluated after each notification so a superseded admission publishes nothing
    // further; the tile reads nothing of the window itself.
    bool publishAdded(Window *window, const std::function<bool()> &current)
    {
        const QPointer<TransientTile> guard(this);
        Q_EMIT windowAdded(window);
        if (!guard || !current()) {
            return false;
        }
        Q_EMIT windowsChanged();
        return guard && current();
    }

    void publishRemoved(Window *window, quint64 generation)
    {
        const QPointer<TransientTile> guard(this);
        const auto controller = m_controller;
        Q_EMIT windowRemoved(window);
        if (guard && !guard->m_destroying && controller && !controller->m_shuttingDown
            && controller->m_generation == generation && controller->m_tile == guard) {
            Q_EMIT windowsChanged();
        }
    }

    void linkToRoot(TransientTile *root)
    {
        // Establish both links privately without Tile::insertChild's manual evacuation.
        m_parentTile = root;
        root->m_children.append(this);
        setParent(root);
    }

    void detachForDestruction()
    {
        if (m_parentTile) {
            auto root = static_cast<TransientTile *>(m_parentTile);
            root->m_children.removeAll(this);
            m_parentTile = nullptr;
        }
        // ChildRemoved observers must not still own the leaf that is being destroyed.
        setParent(nullptr);
    }

    bool applyGeometry(const RectF &geometry, const TransientTileController::Mutation &mutation)
    {
        if (!mutation.current(this)) {
            return false;
        }
        if (m_relativeGeometry.x() == geometry.x() && m_relativeGeometry.y() == geometry.y()
            && m_relativeGeometry.width() == geometry.width() && m_relativeGeometry.height() == geometry.height()) {
            return true;
        }
        m_relativeGeometry = geometry;
        return publishGeometry(geometry, mutation);
    }

    bool publishGeometry(const RectF &geometry, const TransientTileController::Mutation &mutation)
    {
        const auto current = [&]() {
            return mutation.current(this) && m_relativeGeometry == geometry;
        };
        if (!current()) {
            return false;
        }
        Q_EMIT relativeGeometryChanged();
        if (!current()) {
            return false;
        }
        Q_EMIT absoluteGeometryChanged();
        if (!current()) {
            return false;
        }
        Q_EMIT windowGeometryChanged();
        return current();
    }

    QPointer<TransientTileController> m_controller;
    std::shared_ptr<TileManager::TransientRegistration> m_registration;
    bool m_destroying = false;
};

class TransientTileController::Release
{
public:
    explicit Release(TransientTileController *controller, bool notifyLeaf = true, Window::AssignmentStepResult *guarded = nullptr)
        : m_controller(controller)
        , m_window(controller->m_window)
        , m_tile(controller->m_tile)
        , m_generation(controller->m_ownershipGeneration)
        , m_treeGeneration(controller->m_generation)
        , m_notifyLeaf(notifyLeaf)
        , m_guarded(guarded)
    {
        if (!m_window || !m_generation) {
            m_window.clear();
            return;
        }
        m_window->ref();
        m_active = m_window->beginTransientRelease(m_generation);
        if (!m_active) {
            return;
        }
        // All state changes before finish() are callback-free.
        controller->clearAdmission();
        m_window->m_transientOwnership->controller.clear();
        if (m_tile && m_tile->m_windows.contains(m_window)) {
            m_tile->removeMember(m_window);
            m_window->noteTileMembershipChanged();
        }
        m_changes = m_window->detachTransientAssociation(m_generation);
        if (m_guarded) {
            // After this release's own callback-free writes, before its notifications; never
            // refreshed. The result pointer is stack-bounded by the releasing call.
            m_guarded->checkpoint = m_window->makeTileAssignmentCheckpoint();
        }
    }

    ~Release()
    {
        finish();
        if (m_window) {
            m_window->unref();
        }
    }

    bool finish()
    {
        if (m_finished) {
            return m_finalized;
        }
        m_finished = true;
        if (!m_active || !m_window) {
            return false;
        }
        m_window->notifyTransientAssociation(m_generation, m_changes);
        if (m_notifyLeaf && m_tile && !m_tile->m_destroying && m_controller && !m_controller->m_shuttingDown
            && m_controller->m_generation == m_treeGeneration && m_controller->m_tile == m_tile) {
            m_tile->publishRemoved(m_window, m_treeGeneration);
        }
        m_finalized = m_window->finishTransientRelease(m_generation);
        if (m_guarded) {
            // The caller's continuation, decided once after every notification and the
            // finalization, before the releasing call returns.
            m_window->qualifyReleaseContinuation(*m_guarded);
        }
        return m_finalized;
    }

private:
    Q_DISABLE_COPY_MOVE(Release)
    QPointer<TransientTileController> m_controller;
    QPointer<Window> m_window;
    QPointer<TransientTile> m_tile;
    Window::TransientAssociationChanges m_changes;
    quint64 m_generation;
    quint64 m_treeGeneration;
    bool m_notifyLeaf;
    Window::AssignmentStepResult *m_guarded = nullptr;
    bool m_active = false;
    bool m_finished = false;
    bool m_finalized = false;
};

class TransientTileController::Request final : public Window::TransientTileRequest
{
public:
    Request(TransientTileController *controller, Window *window, quint64 generation)
        : TransientTileRequest(window, controller->m_tile, 0)
        , m_controller(controller)
        , m_window(window)
        , m_generation(generation)
    {
    }

private:
    bool authorityIsCurrent() const override
    {
        return m_controller && m_controller->admissionCurrent(m_window, m_generation);
    }

    QPointer<TransientTileController> m_controller;
    QPointer<Window> m_window;
    quint64 m_generation;
};

QString TransientTileController::placementKey(Window *window)
{
    if (!window) {
        return {};
    }
    QString key = window->desktopFileName();
    if (!key.isEmpty()) {
        const auto slash = key.lastIndexOf(QLatin1Char('/'));
        if (slash >= 0) {
            key = key.mid(slash + 1);
        }
        if (key.endsWith(QStringLiteral(".desktop"))) {
            key.chop(8);
        }
    } else {
        key = window->resourceClass();
    }
    return key.toLower();
}

static bool sameFrame(const RectF &left, const RectF &right)
{
    return left.x() == right.x() && left.y() == right.y() && left.width() == right.width() && left.height() == right.height();
}

static std::optional<QString> activityContext(Window *window)
{
#if KWIN_BUILD_ACTIVITIES
    if (auto activities = workspace()->activities()) {
        if (activities->serviceStatus() != KActivities::Consumer::Running) {
            return std::nullopt;
        }
        const auto all = activities->all();
        const auto current = activities->current();
        const auto selected = window->activities();
        if (current.isEmpty() || !all.contains(current)
            || (selected.isEmpty() ? all.size() != 1 : selected.size() != 1 || selected.constFirst() != current)) {
            return std::nullopt;
        }
        return current;
    }
#endif
    return QString();
}

static bool freeOfNativeMembership(Window *window)
{
    for (auto output : workspace()->outputs()) {
        auto manager = workspace()->tileManager(output);
        if (!manager || manager->tearingDown()) {
            return false;
        }
        for (auto desktop : VirtualDesktopManager::self()->desktops()) {
            if (!manager->rootTile(desktop) || !manager->quickRootTile(desktop) || manager->tileForWindow(window, desktop)) {
                return false;
            }
        }
    }
    return true;
}

bool TransientTileController::Mutation::current(const TransientTile *tile) const
{
    return m_controller && !m_controller->m_shuttingDown && m_generation == m_controller->m_generation
        && m_root && m_tile && m_tile == tile && m_manager && m_desktop
        && m_controller->m_root == m_root && m_controller->m_tile == m_tile
        && m_controller->m_manager == m_manager && m_controller->m_desktop == m_desktop
        && validContext(m_manager, m_desktop);
}

static bool validGeometry(const RectF &geometry)
{
    for (qreal value : {geometry.x(), geometry.y(), geometry.width(), geometry.height()}) {
        if (!std::isfinite(value)) {
            return false;
        }
    }
    return geometry.x() >= 0 && geometry.y() >= 0 && geometry.width() > 0 && geometry.height() > 0
        && geometry.x() + geometry.width() <= 1 && geometry.y() + geometry.height() <= 1;
}

TransientTileController::TransientTileController(QObject *parent)
    : QObject(parent)
{
    connect(VirtualDesktopManager::self(), &VirtualDesktopManager::desktopRemoved, this, [this](VirtualDesktop *desktop) {
        if (m_desktop == desktop) {
            clearTree(m_generation);
        }
    });
}

TransientTileController::~TransientTileController()
{
    m_shuttingDown = true;
    const auto revisions = m_workspaceLayoutBatches.keys();
    for (quint64 revision : revisions) {
        cancelWorkspaceLayoutBatch(revision);
    }
    for (auto &batch : m_workspaceLayoutBatches) {
        disconnect(batch.providerRetired);
    }
    m_workspaceLayoutBatches.clear();
    for (auto &entry : m_workspaceLayoutEntries) {
        disconnect(entry.destroyed);
        disconnect(entry.closed);
        disconnect(entry.minimizedChanged);
        disconnect(entry.fullScreenChanged);
        disconnect(entry.maximizedChanged);
    }
    m_workspaceLayoutEntries.clear();
    for (auto &entry : m_automaticWorkspaceLayouts) {
        disconnect(entry.destroyed);
    }
    m_automaticWorkspaceLayouts.clear();
    Release release(this, false);
    const auto root = m_root;
    resetTree();
    if (root) {
        root->setParent(nullptr);
    }
    delete root.data();
    release.finish();
}

TransientTileController::Result TransientTileController::createTree(TileManager *manager, VirtualDesktop *desktop, const RectF &geometry)
{
    if (m_mutating || m_shuttingDown || m_root || m_tile) {
        return Result::Busy;
    }
    if (!validContext(manager, desktop)) {
        return Result::InvalidContext;
    }
    if (!manager->canRegisterTransientRoot(desktop)) {
        return Result::Busy;
    }
    if (!validGeometry(geometry)) {
        return Result::InvalidGeometry;
    }
    if (m_generation == std::numeric_limits<quint64>::max()) {
        return Result::GenerationExhausted;
    }
    Mutation mutation(this);
    QPointer<TransientTileController> guard(this);
    QPointer<TileManager> contextManager(manager);
    QPointer<VirtualDesktop> contextDesktop(desktop);
    QPointer<TransientTile> root;
    QPointer<TransientTile> tile;
    auto cleanup = qScopeGuard([&]() {
        if (root) {
            // A destroyed callback may delete the controller while this root is unpublished.
            root->setParent(nullptr);
        }
        delete root.data();
        delete tile.data();
    });
    root = new TransientTile(this, contextManager, contextDesktop, RectF(0, 0, 1, 1));
    tile = new TransientTile(this, contextManager, contextDesktop, geometry);
    const auto contextValid = [&]() {
        return guard && !guard->m_shuttingDown && validContext(contextManager, contextDesktop);
    };
    tile->linkToRoot(root);
    if (!contextValid() || !root || !tile) {
        return Result::Superseded;
    }
    root->setParent(this);
    if (!contextValid() || !root || !tile) {
        return Result::Superseded;
    }
    m_root = root;
    m_tile = tile;
    m_manager = contextManager;
    m_desktop = contextDesktop;
    ++m_generation;
    root->m_registration = contextManager->registerTransientRoot(root, this, m_generation);
    if (!root->m_registration) {
        resetTree();
        return Result::Refused;
    }
    m_managerDestroyed = connect(contextManager, &QObject::destroyed, this, [this]() {
        clearTree(m_generation);
    });
    m_desktopDestroyed = connect(contextDesktop, &QObject::destroyed, this, [this]() {
        clearTree(m_generation);
    });
    mutation.captureTree();
    cleanup.dismiss();
    Q_EMIT treeChanged();
    return mutation.current(tile) ? Result::Accepted : Result::Superseded;
}

TransientTileController::Result TransientTileController::setGeometry(quint64 generation, const RectF &geometry)
{
    if (m_mutating || m_shuttingDown || m_window) {
        return Result::Busy;
    }
    if (!m_root || !m_tile || generation == 0 || generation != m_generation) {
        return Result::StaleGeneration;
    }
    if (!validContext(m_manager, m_desktop)) {
        return Result::InvalidContext;
    }
    if (!validGeometry(geometry)) {
        return Result::InvalidGeometry;
    }
    Mutation mutation(this);
    return m_tile->applyGeometry(geometry, mutation) ? Result::Accepted : Result::Superseded;
}

TransientTileController::Result TransientTileController::setOwnedWidth(quint64 generation, Window *window, qreal relativeWidth)
{
    return resizeOwnedWidth(generation, window, relativeWidth, nullptr).result;
}

TransientTileController::OwnedWidthResult TransientTileController::setOwnedWidthForProvider(quint64 generation, Window *window, qreal relativeWidth,
                                                                                            const QUuid &provider)
{
    return resizeOwnedWidth(generation, window, relativeWidth, &provider);
}

// With a provider, only the one that admitted the window: checked on the window's own record
// before anything is staged. The target leaves by value; nothing is read for it after dispatch.
TransientTileController::OwnedWidthResult TransientTileController::resizeOwnedWidth(quint64 generation, Window *window, qreal relativeWidth,
                                                                                    const QUuid *provider)
{
    if (m_mutating || m_shuttingDown) {
        return {Result::Busy, std::nullopt};
    }
    if (!m_root || !m_tile || generation == 0 || generation != m_generation) {
        return {Result::StaleGeneration, std::nullopt};
    }
    if (!window || !window->supportsAssignmentGeometryRequest()) {
        return {Result::Ineligible, std::nullopt};
    }
    const auto foreign = [&]() {
        const auto &record = window->m_transientOwnership;
        return provider && (provider->isNull() || !record || record->provider != *provider);
    };
    if (m_window != window) {
        // Untile detaches the owner before the client answers the restore.
        const auto &record = window->m_transientOwnership;
        if (!m_window && record && record->tile == m_tile && record->restoreAttempt && !record->restoreAttempt->cancelled) {
            return {foreign() ? Result::Refused : Result::Busy, std::nullopt};
        }
        return {Result::Ineligible, std::nullopt};
    }
    if (foreign()) {
        return {Result::Refused, std::nullopt};
    }
    const quint64 owner = m_ownershipGeneration;
    if (!m_membershipPublished || !window->transientOwnershipIsCurrent(owner)
        || !window->m_transientOwnership->admitted || window->m_transientOwnership->restoreAttempt
        || !admissionCurrent(window, generation) || !window->canStartOwnedResizeRequest()) {
        return {Result::Busy, std::nullopt};
    }
    auto *const leaf = m_tile.data();
    const RectF oldRelative = leaf->relativeGeometry();
    RectF relative = oldRelative;
    relative.setWidth(relativeWidth);
    if (!validGeometry(relative)) {
        return {Result::InvalidGeometry, std::nullopt};
    }
    const RectF oldTarget = window->m_transientOwnership->target;
    const auto output = m_manager->output();
    const RectF cell = leaf->windowGeometryFor(relative);
    const RectF fitted = window->transientTileFrame(cell);
    RectF target = oldTarget;
    target.setWidth(fitted.width());
    if (!window->isTransientTileTargetFeasible(target) || !window->isTransientTileFrame(target, cell)
        || !output->geometryF().contains(target) || workspace()->outputAt(target.center()) != output) {
        return {Result::Ineligible, std::nullopt};
    }
    if (sameFrame(target, oldTarget) && sameFrame(window->frameGeometry(), target) && sameFrame(window->moveResizeGeometry(), target)) {
        return {Result::Accepted, target};
    }

    Mutation mutation(this);
    // The fence keeps the window alive through dispatch and metadata notifications.
    const auto fence = window->makeTileAssignmentFence();
    leaf->m_relativeGeometry = relative;
    window->m_transientOwnership->target = target;
    const auto current = [&]() {
        // Check lifetime first: a callback can destroy the controller or leaf.
        return mutation.current(leaf) && m_ownershipGeneration == owner && admissionCurrent(window, generation)
            && sameFrame(window->m_transientOwnership->target, target) && sameFrame(leaf->relativeGeometry(), relative);
    };
    const bool layoutTransition = provider && *provider == m_layoutTransitionProvider;
    const auto request = window->requestMoveResizeForOwnership(target, Window::MoveResizeMode::MoveResize, fence, owner, current, layoutTransition);
    if (request.requestGeneration == 0) {
        // No callback has run, so both staged fields still belong to this operation.
        leaf->m_relativeGeometry = oldRelative;
        window->m_transientOwnership->target = oldTarget;
        return {request.result.outcome == Window::AssignmentStepOutcome::Superseded ? Result::Superseded : Result::Refused, std::nullopt};
    }
    // Metadata is observable even if dispatch or a notification released this window.
    if (!sameFrame(oldRelative, relative) && mutation.current(leaf)) {
        leaf->publishGeometry(relative, mutation);
    }
    if (request.result.outcome != Window::AssignmentStepOutcome::AppliedCurrent || !window->assignmentResultIsCurrent(request.result)) {
        return {Result::Superseded, std::nullopt};
    }
    return {Result::Accepted, target};
}

TransientTileController::Result TransientTileController::clearTree(quint64 generation)
{
    if (m_shuttingDown) {
        return Result::Busy;
    }
    if (!m_root || generation == 0 || generation != m_generation) {
        return Result::StaleGeneration;
    }
    Mutation mutation(this);
    Release release(this, false);
    const auto root = m_root;
    resetTree();
    QPointer<TransientTileController> guard(this);
    root->setParent(nullptr);
    delete root.data();
    release.finish();
    if (!guard) {
        return Result::Superseded;
    }
    Q_EMIT treeChanged();
    return guard ? Result::Accepted : Result::Superseded;
}

void TransientTileController::resetTree()
{
    m_layoutTransitionProvider = {};
    if (m_manager && m_root) {
        m_manager->unregisterTransientRoot(m_desktop, m_root, this, m_generation);
    }
    disconnect(m_managerDestroyed);
    disconnect(m_desktopDestroyed);
    m_root.clear();
    m_tile.clear();
    m_manager.clear();
    m_desktop.clear();
}

void TransientTileController::nodeAboutToBeDestroyed(TransientTile *node)
{
    if (node != m_root && node != m_tile) {
        return;
    }
    Mutation mutation(this);
    Release release(this, false);
    const auto root = m_root;
    const auto generation = m_generation;
    resetTree();
    QPointer<TransientTileController> guard(this);
    node->detachForDestruction();
    if (root) {
        root->setParent(nullptr);
    }
    if (root && root != node) {
        // Do not delete the parent while its child is still unwinding its destructor.
        root->deleteLater();
    }
    release.finish();
    if (guard) {
        QMetaObject::invokeMethod(this, [this, generation]() {
            if (!m_shuttingDown && m_generation == generation) {
                Q_EMIT treeChanged();
            }
        }, Qt::QueuedConnection);
    }
}

void TransientTileController::clearAdmission()
{
    disconnect(m_windowClosed);
    disconnect(m_providerRetired);
    disconnect(m_keyConflict);
    m_window.clear();
    m_ownershipGeneration = 0;
    m_membershipPublished = false;
    m_key.clear();
    m_activity.clear();
}

bool TransientTileController::admissionCurrent(Window *window, quint64 generation) const
{
    if (m_shuttingDown || !m_root || !m_tile || generation != m_generation || m_window != window
        || !window || window->isDeleted() || !window->isNormalWindow() || window->isTransient() || window->isMinimized()
        || !validContext(m_manager, m_desktop) || window->moveResizeOutput() != m_manager->output()
        || window->desktops().size() != 1 || window->desktops().constFirst() != m_desktop || placementKey(window) != m_key) {
        return false;
    }
    const auto activity = activityContext(window);
    if (!activity || *activity != m_activity) {
        return false;
    }
    if (m_ownershipGeneration && (!window->m_transientOwnership || window->m_transientOwnership->generation != m_ownershipGeneration || window->m_transientOwnership->controller != this)) {
        return false;
    }
    if (m_ownershipGeneration) {
        const auto &ownership = *window->m_transientOwnership;
        if (!window->transientProviderIsCurrent(ownership)
            || !window->isTransientTileFrame(ownership.target, m_tile->windowGeometry())
            || !window->isTransientTileTargetFeasible(ownership.target)) {
            return false;
        }
        if (ownership.progress == Window::TransientRequestProgress::NoRequest
            && (window->geometryRequestGeneration() != ownership.initialGeometryGeneration
                || !sameFrame(window->frameGeometry(), ownership.floating) || !sameFrame(window->moveResizeGeometry(), ownership.floating)
                || (!ownership.executing && !window->canStartTransientTileRequest(ownership.target)))) {
            return false;
        }
    }
    return !m_membershipPublished
        || (m_tile->windows().contains(window) && window->m_transientOwnership
            && window->m_transientOwnership->phase == Window::TransientOwnershipPhase::Owned
            && window->m_transientOwnership->writer
            && window->m_transientOwnership->writer->ownsReservation(window->internalId(), QString::number(m_ownershipGeneration)));
}

bool TransientTileController::enableLayoutTransitions(quint64 generation, const QUuid &provider)
{
    const auto writer = workspace()->placementWriter();
    if (!m_root || !m_tile || m_mutating || m_shuttingDown || generation != m_generation
        || !writer || !writer->isProviderRegistered(provider)
        || (m_window && (!m_window->m_transientOwnership || m_window->m_transientOwnership->provider != provider || !admissionCurrent(m_window, generation)))) {
        return false;
    }
    m_layoutTransitionProvider = provider;
    return true;
}

bool TransientTileController::layoutTransitionTreeIsCurrent(quint64 generation) const
{
    const auto writer = workspace()->placementWriter();
    return generation > 0 && generation == m_generation && m_membershipPublished && !m_shuttingDown
        && writer && writer->isProviderRegistered(m_layoutTransitionProvider)
        && m_window && m_window->m_transientOwnership
        && m_window->m_transientOwnership->provider == m_layoutTransitionProvider
        && admissionCurrent(m_window, generation);
}

bool TransientTileController::restoreLayoutMasterWindow(quint64 generation, Window *window, const QUuid &provider)
{
    if (m_mutating || m_shuttingDown || !window || window != m_window
        || provider != m_layoutTransitionProvider || !layoutTransitionTreeIsCurrent(generation)) {
        return false;
    }
    window->ref();
    const auto lifetime = qScopeGuard([window]() {
        window->unref();
    });
    const auto consumed = window->consumeExplicitUntileOrRestore(true);
    if (consumed == Window::TransientRestoreConsumption::NotOwned
        || consumed == Window::TransientRestoreConsumption::NoStart) {
        return false;
    }
    if (!window->isDeleted()) {
        workspace()->raiseWindow(window);
        if (!window->isDeleted()) {
            workspace()->requestFocus(window);
        }
    }
    return true;
}

bool TransientTileController::restoreLayoutStackWindow(quint64 generation, Window *window, const RectF &frame, const QUuid &provider)
{
    if (m_mutating || m_shuttingDown || !window || window->isDeleted() || window == m_window || provider != m_layoutTransitionProvider
        || !layoutTransitionTreeIsCurrent(generation)
        || window->m_geometryRequestOrigin.layoutTreeGeneration() != generation
        || window->geometryRequestGeneration() == std::numeric_limits<quint64>::max()
        || !window->readyForPainting() || window->isMinimized() || !window->isMovable() || !window->isResizable()
        || window->isFullScreen() || window->isRequestedFullScreen()
        || window->maximizeMode() != MaximizeMode::MaximizeRestore
        || window->requestedMaximizeMode() != MaximizeMode::MaximizeRestore
        || window->tile() || window->requestedTile()
        || window->desktops() != QList<VirtualDesktop *>{m_desktop}
        || window->moveResizeOutput() != m_manager->output()
        || window->isInteractiveMoveResize() || frame.isEmpty()) {
        return false;
    }
    for (qreal value : {frame.x(), frame.y(), frame.width(), frame.height()}) {
        if (!std::isfinite(value)) {
            return false;
        }
    }
    constexpr qreal kMaxLayoutDimension = 32767.0;
    if (frame.width() > kMaxLayoutDimension || frame.height() > kMaxLayoutDimension
        || !workspace()->clientArea(MaximizeArea, m_manager->output()).intersects(frame)) {
        return false;
    }
    if (const auto xdg = qobject_cast<XdgToplevelWindow *>(window)) {
        if (!xdg->isWorkspaceLayoutRestoreTargetFeasible(frame)) {
            return false;
        }
    } else if (window->constrainFrameSize(frame.size()) != frame.size()) {
        return false;
    }
    window->performMoveResize(frame, Window::MoveResizeMode::MoveResize,
                              Window::GeometryRequestOrigin{Window::GeometryRequestOrigin::Kind::LayoutStackRestore, true, 0, {.provider = provider}});
    return true;
}

QSizeF TransientTileController::workspaceLayoutMinimum(Window *window)
{
    if (!window || window->isDeleted()) {
        return {};
    }
    const auto minimum = window->minSize();
    if (const auto xdg = qobject_cast<XdgToplevelWindow *>(window); xdg && xdg->surface()) {
        const qreal scale = xdg->nextTargetScale();
        const qreal clientScale = xdg->surface()->serverScale() * xdg->surface()->compositorToClientScale();
        if (std::isfinite(scale) && scale > 0 && std::isfinite(clientScale) && clientScale > 0) {
            const auto fittedMinimum = [scale, clientScale](qreal length) {
                // The minimum must survive both grids. At 133⅓%, a 160px client minimum
                // can commit as 159.75px and fail the frame's size constraint.
                const qreal minimumPixels = std::ceil(length * scale);
                const qreal clientUnits = std::ceil(std::max(length, (minimumPixels - 0.5) / scale) * clientScale);
                const qreal fitted = snapToPixels(clientUnits / clientScale, scale);
                return fitted >= length || qFuzzyCompare(fitted, length)
                    ? fitted
                    : snapToPixels((clientUnits + 1) / clientScale, scale);
            };
            return xdg->nextClientSizeToFrameSize(QSizeF(fittedMinimum(minimum.width()), fittedMinimum(minimum.height())));
        }
    }
    return window->nextClientSizeToFrameSize(minimum);
}

void TransientTileController::setAutomaticWorkspaceLayout(Window *window, quint64 geometryGeneration)
{
    const QUuid id = window->internalId();
    if (auto it = m_automaticWorkspaceLayouts.find(id); it != m_automaticWorkspaceLayouts.end()) {
        it->geometryGeneration = geometryGeneration;
        return;
    }
    const auto conn = connect(window, &QObject::destroyed, this, [this, id]() {
        m_automaticWorkspaceLayouts.remove(id);
    });
    m_automaticWorkspaceLayouts.insert(id, {geometryGeneration, conn});
}

void TransientTileController::clearAutomaticWorkspaceLayout(const QUuid &id)
{
    if (auto it = m_automaticWorkspaceLayouts.find(id); it != m_automaticWorkspaceLayouts.end()) {
        disconnect(it->destroyed);
        m_automaticWorkspaceLayouts.erase(it);
    }
}

bool TransientTileController::hasAutomaticWorkspaceLayout(const Window *window) const
{
    if (!window) {
        return false;
    }
    const auto &origin = window->m_geometryRequestOrigin;
    if (origin.kind != Window::GeometryRequestOrigin::Kind::WorkspaceLayout) {
        return false;
    }
    const auto it = m_automaticWorkspaceLayouts.constFind(window->internalId());
    return it != m_automaticWorkspaceLayouts.constEnd()
        && it->geometryGeneration == origin.geometryGeneration;
}

void TransientTileController::trackWorkspaceLayoutWindow(Window *window, quint64 geometryGeneration, const RectF &target, bool restore)
{
    const QUuid id = window->internalId();
    if (auto entry = m_workspaceLayoutEntries.find(id); entry != m_workspaceLayoutEntries.end()) {
        const quint64 oldRevision = entry->revision;
        cancelWorkspaceLayoutBatch(oldRevision);
    }
    m_workspaceLayoutBatches[m_workspaceLayoutRevision].pending.insert(id);
    auto &slot = m_workspaceLayoutEntries[id];
    slot = {window, geometryGeneration, m_workspaceLayoutRevision, target, restore, false, {}, {}, {}, {}, {}};
    const auto cancelForWindow = [this, id]() {
        const auto entry = m_workspaceLayoutEntries.constFind(id);
        if (entry != m_workspaceLayoutEntries.constEnd()) {
            cancelWorkspaceLayoutBatch(entry->revision);
        }
    };
    const QPointer<Window> guarded(window);
    slot.destroyed = connect(window, &QObject::destroyed, this, cancelForWindow);
    slot.closed = connect(window, &Window::closed, this, cancelForWindow);
    slot.minimizedChanged = connect(window, &Window::minimizedChanged, this, cancelForWindow);
    slot.fullScreenChanged = connect(window, &Window::fullScreenChanged, this, [guarded, cancelForWindow]() {
        if (guarded && guarded->isFullScreen()) {
            cancelForWindow();
        }
    });
    slot.maximizedChanged = connect(window, &Window::maximizedChanged, this, [guarded, cancelForWindow]() {
        if (guarded && guarded->maximizeMode() != MaximizeRestore) {
            cancelForWindow();
        }
    });
}

void TransientTileController::clearWorkspaceLayoutEntry(const QUuid &id, quint64 revision)
{
    const auto entry = m_workspaceLayoutEntries.find(id);
    if (entry != m_workspaceLayoutEntries.end() && entry->revision == revision) {
        disconnect(entry->destroyed);
        disconnect(entry->closed);
        disconnect(entry->minimizedChanged);
        disconnect(entry->fullScreenChanged);
        disconnect(entry->maximizedChanged);
        m_workspaceLayoutEntries.erase(entry);
    }
}

void TransientTileController::settleWorkspaceLayoutWindow(const QUuid &id, bool queuedSignal)
{
    const auto entry = m_workspaceLayoutEntries.constFind(id);
    if (entry == m_workspaceLayoutEntries.constEnd()) {
        return;
    }
    const quint64 revision = entry->revision;
    m_workspaceLayoutBatches[revision].pending.remove(id);
    clearWorkspaceLayoutEntry(id, revision);
    pruneWorkspaceLayoutPending(revision, queuedSignal);
}

void TransientTileController::cancelWorkspaceLayoutBatch(quint64 revision)
{
    auto batch = m_workspaceLayoutBatches.find(revision);
    if (batch == m_workspaceLayoutBatches.end() || batch->status != 0) {
        return;
    }
    batch->status = 3;
    disconnect(batch->providerRetired);
    for (const auto &id : std::as_const(batch->pending)) {
        clearWorkspaceLayoutEntry(id, revision);
    }
    batch->pending.clear();
}

void TransientTileController::pruneWorkspaceLayoutPending(quint64 revision, bool queuedSignal)
{
    auto batch = m_workspaceLayoutBatches.find(revision);
    if (batch == m_workspaceLayoutBatches.end() || batch->status != 0 || !batch->pending.isEmpty()) {
        return;
    }
    batch->status = 1;
    disconnect(batch->providerRetired);
    if (queuedSignal) {
        QMetaObject::invokeMethod(this, [this, revision]() {
            if (!m_shuttingDown) {
                Q_EMIT workspaceLayoutSettled(revision);
            }
        }, Qt::QueuedConnection);
    } else {
        Q_EMIT workspaceLayoutSettled(revision);
    }
}

void TransientTileController::commitWorkspaceLayout(Window *window, const QRectF &frame, bool acknowledged, bool hasBuffer,
                                                    const Window::GeometryRequestOrigin &origin)
{
    if (m_shuttingDown || !window) {
        return;
    }
    auto entry = m_workspaceLayoutEntries.find(window->internalId());
    if (entry == m_workspaceLayoutEntries.end()) {
        return;
    }
    if (!window->geometryRequestIsCurrent(entry->geometryGeneration)
        || window->isFullScreen() || window->maximizeMode() != MaximizeRestore) {
        cancelWorkspaceLayoutBatch(entry->revision);
        return;
    }
    if (origin.geometryGeneration < entry->geometryGeneration) {
        return;
    }
    if (origin.kind != Window::GeometryRequestOrigin::Kind::WorkspaceLayout) {
        cancelWorkspaceLayoutBatch(entry->revision);
        return;
    }
    const quint64 revision = entry->revision;
    auto batch = m_workspaceLayoutBatches.find(revision);
    if (batch == m_workspaceLayoutBatches.end() || batch->status != 0) {
        return;
    }
    const quint64 generation = entry->geometryGeneration;
    if (acknowledged && origin.geometryGeneration == generation) {
        entry->acknowledged = true;
    }
    if (!entry->acknowledged || origin.geometryGeneration != generation) {
        return;
    }
    const RectF committed(frame);
    const auto matchesTarget = [&](const RectF &candidate) {
        if (candidate == entry->target) {
            return true;
        }
        if (const auto xdg = qobject_cast<const XdgToplevelWindow *>(window)) {
            return xdg->matchesWorkspaceLayoutFrame(candidate, entry->target);
        }
        return false;
    };
    // A no-buffer ACK says nothing about a size response yet, even when the client is active.
    if (!matchesTarget(committed) && !hasBuffer) {
        return;
    }
    if (matchesTarget(committed) && committed == window->frameGeometry()
        && (window->moveResizeGeometry() == committed || window->moveResizeGeometry() == entry->target)) {
        if (!window->workspaceLayoutPendingGeneration(generation)) {
            settleWorkspaceLayoutWindow(window->internalId());
        }
        return;
    }
    if (!hasBuffer) {
        return;
    }
    batch->status = 2;
    disconnect(batch->providerRetired);
    for (const auto &id : std::as_const(batch->pending)) {
        clearWorkspaceLayoutEntry(id, revision);
    }
    batch->pending.clear();
    Q_EMIT workspaceLayoutMismatch(revision, frame);
}

std::optional<RectF> TransientTileController::pendingWorkspaceLayoutTarget(const Window *window,
                                                                           const Window::GeometryRequestOrigin &origin) const
{
    if (!window || origin.kind != Window::GeometryRequestOrigin::Kind::WorkspaceLayout) {
        return std::nullopt;
    }
    const auto entry = m_workspaceLayoutEntries.constFind(window->internalId());
    if (entry == m_workspaceLayoutEntries.constEnd() || !entry->acknowledged
        || entry->geometryGeneration != origin.geometryGeneration
        || !window->geometryRequestIsCurrent(entry->geometryGeneration)
        || window->isFullScreen() || window->maximizeMode() != MaximizeRestore
        || window->workspaceLayoutPendingGeneration(entry->geometryGeneration)) {
        return std::nullopt;
    }
    const auto batch = m_workspaceLayoutBatches.constFind(entry->revision);
    if (batch == m_workspaceLayoutBatches.constEnd() || batch->status != 0) {
        return std::nullopt;
    }
    return entry->target;
}

int TransientTileController::workspaceLayoutStatus(qulonglong revision) const
{
    const auto batch = m_workspaceLayoutBatches.constFind(revision);
    return batch == m_workspaceLayoutBatches.constEnd() ? -1 : batch->status;
}

TransientTileController::Result TransientTileController::applyWorkspaceLayout(LogicalOutput *output, VirtualDesktop *desktop,
                                                                              const QList<WorkspaceFrame> &frames, bool restore,
                                                                              const QUuid &provider, quint64 *revisionOut)
{
    auto *ws = workspace();
    const QPointer<TransientPlacementWriter> writer(ws->placementWriter());
    if (!writer || !writer->isProviderRegistered(provider)) {
        return Result::Refused;
    }
    if (m_mutating || m_shuttingDown) {
        return Result::Busy;
    }
    if (!output || !desktop || !ws->outputs().contains(output)
        || !VirtualDesktopManager::self()->desktops().contains(desktop)) {
        return Result::InvalidContext;
    }
    const RectF area = ws->clientArea(MaximizeArea, output);
    const auto eligible = [&](Window *window, bool restoring) {
        return window && !window->isDeleted() && window->readyForPainting() && window->isNormalWindow() && !window->isTransient()
            && (!window->isMinimized() || restoring) && window->isOnCurrentActivity()
            && window->desktops() == QList<VirtualDesktop *>{desktop} && window->moveResizeOutput() == output
            && !window->hasTransientOwnershipRecord() && !window->tile() && !window->requestedTile()
            && window->isMovable() && window->isResizable() && !window->isInteractiveMoveResize()
            && !window->isFullScreen() && !window->isRequestedFullScreen()
            && window->maximizeMode() == MaximizeMode::MaximizeRestore
            && window->requestedMaximizeMode() == MaximizeMode::MaximizeRestore
            && freeOfNativeMembership(window);
    };
    struct PendingFrame
    {
        QPointer<Window> window;
        RectF target;
        RectF previousTarget;
        Window::GeometryRequestOrigin previousOrigin;
        quint64 geometryGeneration;
        bool minimized;
        bool wasAutomatic;
    };
    QList<PendingFrame> pending;
    QSet<QUuid> seen;
    const auto targetFeasible = [restore](Window *window, const RectF &target) {
        if (restore) {
            if (const auto xdg = qobject_cast<XdgToplevelWindow *>(window)) {
                return xdg->isWorkspaceLayoutRestoreTargetFeasible(target);
            }
        }
        return window->isTransientTileTargetFeasible(target);
    };
    for (const auto &[id, frame] : frames) {
        Window *window = ws->findWindow(id);
        if (!eligible(window, true) || seen.contains(id)) {
            return Result::Ineligible;
        }
        const auto &origin = window->m_geometryRequestOrigin;
        const bool owned = origin.kind == Window::GeometryRequestOrigin::Kind::WorkspaceLayout && origin.authority.provider == provider;
        if (restore && !owned) {
            return Result::Refused;
        }
        if (window->isMinimized() && !owned) {
            return Result::Ineligible;
        }
        if (window->geometryRequestGeneration() >= std::numeric_limits<quint64>::max() - 1) {
            return Result::GenerationExhausted;
        }
        const auto coordinates = {frame.x(), frame.y(), frame.width(), frame.height()};
        const bool finite = std::ranges::all_of(coordinates, [](qreal value) {
            return std::isfinite(value);
        });
        if (!finite || frame.isEmpty() || (restore ? !area.intersects(frame) : !area.contains(frame))) {
            return Result::InvalidGeometry;
        }
        const RectF target = restore ? window->transientFloatingImage(frame) : window->transientTileFrame(frame);
        if (!targetFeasible(window, target) || (restore && !area.intersects(target))) {
            return Result::InvalidGeometry;
        }
        const bool overlaps = !restore && std::ranges::any_of(pending, [&](const auto &other) {
            return other.target.intersects(target);
        });
        if (!restore && (!frame.contains(target) || overlaps)) {
            return Result::InvalidGeometry;
        }
        seen.insert(id);
        pending.push_back({window, target, window->moveResizeGeometry(), origin,
                           window->geometryRequestGeneration(), window->isMinimized(),
                           hasAutomaticWorkspaceLayout(window)});
    }

    const QPointer<TransientTileController> controller(this);
    const QPointer<LogicalOutput> contextOutput(output);
    const QPointer<VirtualDesktop> contextDesktop(desktop);
    const auto current = [&]() {
        return controller && !controller->m_shuttingDown && contextOutput && contextDesktop && writer
            && writer->isProviderRegistered(provider) && ws->outputs().contains(output)
            && VirtualDesktopManager::self()->desktops().contains(desktop) && ws->clientArea(MaximizeArea, output) == area;
    };
    const auto memberCurrent = [&](const PendingFrame &entry, quint64 generation) {
        return eligible(entry.window, true) && entry.window->isMinimized() == entry.minimized
            && entry.window->geometryRequestIsCurrent(generation);
    };
    const quint64 revision = ++m_workspaceLayoutRevision;
    {
        const Mutation mutation(this);
        auto &batch = m_workspaceLayoutBatches[revision];
        batch.providerRetired = connect(writer, &TransientPlacementWriter::providerRetired, this, [this, revision, provider](const QUuid &retired) {
            if (retired == provider) {
                cancelWorkspaceLayoutBatch(revision);
            }
        });
        while (m_workspaceLayoutBatches.size() > 64) {
            auto oldest = m_workspaceLayoutBatches.begin();
            while (oldest != m_workspaceLayoutBatches.end() && oldest.value().status == 0) {
                ++oldest;
            }
            if (oldest == m_workspaceLayoutBatches.end()) {
                break;
            }
            disconnect(oldest.value().providerRetired);
            m_workspaceLayoutBatches.erase(oldest);
        }
        qsizetype dispatched = 0;
        auto rollback = qScopeGuard([&]() {
            if (!controller) {
                return;
            }
            cancelWorkspaceLayoutBatch(revision);
            // A geometry signal can change another member mid-dispatch. Undo only the
            // requests this batch still owns, leaving the newer request alone.
            while (dispatched > 0) {
                const auto &entry = pending[--dispatched];
                if (controller && contextOutput && contextDesktop && eligible(entry.window, true)
                    && entry.window->geometryRequestIsCurrent(entry.geometryGeneration + 1)) {
                    auto origin = entry.previousOrigin;
                    if (origin.kind == Window::GeometryRequestOrigin::Kind::Restoration
                        || origin.kind == Window::GeometryRequestOrigin::Kind::OwnedGeometry
                        || origin.kind == Window::GeometryRequestOrigin::Kind::Unclassified) {
                        origin = Window::GeometryRequestOrigin{Window::GeometryRequestOrigin::Kind::Ordinary};
                    }
                    origin.layoutTransition = false;
                    if (entry.wasAutomatic && origin.kind == Window::GeometryRequestOrigin::Kind::WorkspaceLayout) {
                        setAutomaticWorkspaceLayout(entry.window, entry.geometryGeneration + 2);
                    } else {
                        clearAutomaticWorkspaceLayout(entry.window->internalId());
                    }
                    entry.window->performMoveResize(entry.previousTarget, Window::MoveResizeMode::MoveResize, origin);
                }
            }
        });
        for (const auto &entry : pending) {
            if (!current() || !memberCurrent(entry, entry.geometryGeneration)
                || !targetFeasible(entry.window, entry.target)) {
                return Result::Superseded;
            }
            ++dispatched;
            trackWorkspaceLayoutWindow(entry.window, entry.geometryGeneration + 1, entry.target, restore);
            if (restore) {
                clearAutomaticWorkspaceLayout(entry.window->internalId());
            } else {
                setAutomaticWorkspaceLayout(entry.window, entry.geometryGeneration + 1);
            }
            entry.window->performMoveResize(entry.target, Window::MoveResizeMode::MoveResize,
                                            Window::GeometryRequestOrigin{Window::GeometryRequestOrigin::Kind::WorkspaceLayout, true, 0, {.provider = provider}});
            if (!current() || !entry.window || !entry.window->geometryRequestIsCurrent(entry.geometryGeneration + 1)) {
                return Result::Superseded;
            }
        }
        const bool allCurrent = std::ranges::all_of(pending, [&](const auto &entry) {
            return memberCurrent(entry, entry.geometryGeneration + 1);
        });
        if (!allCurrent) {
            return Result::Superseded;
        }
        rollback.dismiss();
    }
    if (revisionOut) {
        *revisionOut = revision;
    }
    for (const auto &entry : pending) {
        if (!controller) {
            break;
        }
        if (entry.window && m_workspaceLayoutEntries.contains(entry.window->internalId())
            && entry.window->frameGeometry() == entry.window->moveResizeGeometry()
            && !entry.window->workspaceLayoutPendingGeneration(entry.geometryGeneration + 1)) {
            settleWorkspaceLayoutWindow(entry.window->internalId(), true);
        }
    }
    if (controller) {
        pruneWorkspaceLayoutPending(revision, true);
    }
    return Result::Accepted;
}

TransientTileController::Result TransientTileController::placeStackWindow(quint64 generation, Window *window, const RectF &cell,
                                                                          const QUuid &provider)
{
    if (!generation || generation != m_generation || !m_window) {
        return Result::StaleGeneration;
    }
    if (m_mutating || !m_membershipPublished || !m_window->m_transientOwnership
        || !admissionCurrent(m_window, generation)) {
        return Result::Busy;
    }
    if (provider != m_window->m_transientOwnership->provider) {
        return Result::Refused;
    }
    if (!window || window == m_window || window->isDeleted() || !window->readyForPainting() || !window->isNormalWindow()
        || window->isTransient() || window->isMinimized() || window->hasTransientOwnershipRecord()
        || window->tile() || window->requestedTile()
        || window->desktops().size() != 1 || window->desktops().constFirst() != m_desktop
        || window->moveResizeOutput() != m_manager->output()
        || (!m_activity.isEmpty() && !window->isOnActivity(m_activity))
        || !window->isMovable() || !window->isResizable()
        || window->isFullScreen() || window->isRequestedFullScreen() || window->isInteractiveMoveResize()
        || window->maximizeMode() != MaximizeMode::MaximizeRestore
        || window->requestedMaximizeMode() != MaximizeMode::MaximizeRestore || !freeOfNativeMembership(window)) {
        return Result::Ineligible;
    }
    for (qreal value : {cell.x(), cell.y(), cell.width(), cell.height()}) {
        if (!std::isfinite(value)) {
            return Result::InvalidGeometry;
        }
    }
    if (cell.isEmpty() || !workspace()->clientArea(MaximizeArea, m_manager->output()).contains(cell)
        || window->constrainFrameSize(cell.size()) != cell.size()) {
        return Result::InvalidGeometry;
    }
    const auto before = window->geometryRequestGeneration();
    if (before == std::numeric_limits<quint64>::max()) {
        return Result::GenerationExhausted;
    }
    const QPointer<TransientTileController> controller(this);
    const auto master = m_window;
    const auto ownership = m_ownershipGeneration;
    QPointer<Window> guard(window);
    const quint64 motionTree = provider == m_layoutTransitionProvider ? generation : 0;
    window->performMoveResize(cell, Window::MoveResizeMode::MoveResize,
                              Window::GeometryRequestOrigin{Window::GeometryRequestOrigin::Kind::StackPlacement, motionTree != 0, 0, {{motionTree, 0}}});
    // Geometry notifications may end the tree or place a newer cell. Check the admitted
    // tree as well as the request, without blocking teardown or same-tree placements.
    if (!controller || !guard || !guard->geometryRequestIsCurrent(before + 1) || !guard->hasAutomaticStackPlacement()
        || !controller->m_membershipPublished || controller->m_ownershipGeneration != ownership
        || !controller->admissionCurrent(master, generation)) {
        return Result::Superseded;
    }
    return Result::Accepted;
}

TransientTileController::Result TransientTileController::admit(quint64 generation, Window *window, TransientPlacementWriter *writer,
                                                               const QUuid &provider, const QString &key, quint64 providerRevision, quint64 mapRevision)
{
    if (m_mutating || m_shuttingDown || m_window || (window && window->m_transientOwnership)) {
        return Result::Busy;
    }
    if (!m_root || !m_tile || !generation || generation != m_generation) {
        return Result::StaleGeneration;
    }
    const auto activity = window ? activityContext(window) : std::nullopt;
    // The complete preflight, before any provisional admission state: the window's eligibility
    // here (an ordinary membership anywhere stays ineligible) and on the window (no ownership,
    // active request, association or unresolved marker; a backend that can start the request,
    // which refuses X11 before any reservation; the native geometry settled; the target feasible),
    // then the headroom for the whole synchronous path and its failure cleanup, a known shortage
    // refused rather than superseded after a write.
    if (!window || !writer || !activity || key.isEmpty() || placementKey(window) != key || !freeOfNativeMembership(window)
        || !window->transientAdmissionEligible(window->transientTileFrame(m_tile->windowGeometry()))) {
        return Result::Ineligible;
    }
    if (!window->transientAdmissionHeadroom()) {
        return Result::Refused;
    }
    Mutation mutation(this);
    const QPointer<TransientTileController> guard(this);
    window->ref();
    const auto lifetime = qScopeGuard([window]() {
        window->unref();
    });
    m_window = window;
    m_key = key;
    m_activity = *activity;
    if (!admissionCurrent(window, generation)) {
        clearAdmission();
        return Result::Ineligible;
    }
    const auto ownership = window->prepareTransientOwnership(writer, provider, key, providerRevision, mapRevision,
                                                             std::make_unique<Request>(this, window, generation));
    if (!ownership) {
        clearAdmission();
        return Result::Refused;
    }
    m_ownershipGeneration = ownership;
    window->m_transientOwnership->controller = this;
    const QPointer<Window> guardedWindow(window);
    m_windowClosed = connect(window, &Window::closed, this, [this, guardedWindow, ownership]() {
        if (guardedWindow) {
            releaseWindow(guardedWindow, ownership);
        }
    });
    m_providerRetired = connect(writer, &TransientPlacementWriter::providerRetired, this, [this, guardedWindow, provider, ownership](const QUuid &retired) {
        if (provider == retired && guardedWindow) {
            releaseWindow(guardedWindow, ownership);
        }
    });
    const auto id = window->internalId();
    m_keyConflict = connect(writer, &TransientPlacementWriter::keyConflict, this, [this, guardedWindow, id, ownership](const QString &, const QUuid &owner, const QString &token) {
        if (owner == id && token == QString::number(ownership) && guardedWindow) {
            releaseWindow(guardedWindow, ownership);
        }
    });
    if (!window->activateTransientOwnership(ownership) || !m_tile->addMember(window)) {
        releaseWindow(window, ownership);
        return Result::Refused;
    }
    // The transient membership is recorded before its publication; a membership change or an
    // otherwise-valid public membership no-op made by a publication callback is newer intent that
    // no later fence of this admission would otherwise see.
    window->noteTileMembershipChanged();
    // The admission's own currentness, this attempt's stable constraint: the controller, its tree
    // and leaf with their generation, the exact window and ownership generation, the writer and
    // provider, the frozen context, the published membership. It is the publication's provenance
    // and, carried into the native request's continuation, the application's.
    const auto admission = [guard, this, window, generation]() {
        return guard && admissionCurrent(window, generation);
    };
    // The publication's continuation: the checkpoint sealed here, after the admission's own
    // callback-free writes and before its first notification, with the admission's currentness
    // as an operation provenance (the owner is Owned, but its association is installed only by
    // the request, so the ownership provenance belongs to the application). Evaluated after each
    // notification; never refreshed.
    Window::AssignmentStepResult publication;
    publication.checkpoint = window->makeTileAssignmentCheckpoint();
    publication.owned = Window::OwnedProvenance().withConstraint(admission);
    const auto publicationCurrent = [window, &publication]() {
        return window->assignmentResultIsCurrent(publication);
    };
    m_membershipPublished = true;
    if (!m_tile->publishAdded(window, publicationCurrent)) {
        window->revokeTransientOwnership(ownership);
        return Result::Superseded;
    }
    // Through the native request: its receipt (this attempt's progress and proof) and the
    // continuation it qualifies beyond the request's destruction, bound to the admission's
    // currentness. Accepted needs both the applied receipt and a current continuation, checked
    // once more after the application returned; anything else releases this attempt's
    // membership and association only, the restoration's barrier kept where the request was made.
    const auto application = window->applyTransientOwnershipGuarded(ownership, admission);
    if (guard && application.receipt.outcome == Window::TransientRequestOutcome::Applied
        && application.continuation.outcome == Window::AssignmentStepOutcome::AppliedCurrent
        && window->assignmentResultIsCurrent(application.continuation)) {
        // The admission is done: its proof against the provider's revision ends here, after
        // the application and not before it. The provider's later records (other keys, the
        // owner's own restored frame) leave the ownership current.
        if (window->m_transientOwnership) {
            window->m_transientOwnership->admitted = true;
        }
        return Result::Accepted;
    }
    window->revokeTransientOwnership(ownership);
    return Result::Superseded;
}

bool TransientTileController::releaseWindow(Window *window, quint64 generation, Window::AssignmentStepResult *guarded)
{
    if (m_window != window || m_ownershipGeneration != generation) {
        if (window && window->m_transientOwnership && window->m_transientOwnership->generation == generation
            && window->m_transientOwnership->controller == this) {
            window->m_transientOwnership->controller.clear();
            return window->revokeTransientOwnership(generation, guarded);
        }
        return false;
    }
    Mutation mutation(this);
    Release release(this, true, guarded);
    return release.finish();
}

quint64 TransientTileController::generation() const
{
    return m_root && m_tile ? m_generation : 0;
}

Tile *TransientTileController::rootTile() const
{
    return m_root;
}

Tile *TransientTileController::tile() const
{
    return m_tile;
}

} // namespace KWin

#include "moc_transienttilecontroller.cpp"
