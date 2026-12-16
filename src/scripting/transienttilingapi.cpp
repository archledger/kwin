/*
    SPDX-FileCopyrightText: 2026 Wisbendji Fimerlus <archledger236@gmail.com>
    SPDX-License-Identifier: GPL-2.0-or-later
*/

#include "transienttilingapi.h"

#include "config-kwin.h"

#include "core/output.h"
#include "options.h"
#include "tiles/tile.h"
#include "tiles/tilemanager.h"
#include "utils/common.h"
#include "virtualdesktops.h"
#include "window.h"
#include "workspace.h"

#if KWIN_BUILD_NOTIFICATIONS
#include <KLocalizedString>
#include <KNotification>
#endif

namespace KWin
{

using Origin = TransientPlacementWriter::Origin;

namespace
{

QUuid parseCanonicalToken(const QString &token)
{
    const QUuid parsed(token);
    if (parsed.isNull() || parsed.toString() != token) {
        return {};
    }
    return parsed;
}

} // namespace

TransientTilingApi::TransientTilingApi(Workspace *workspace, QObject *parent)
    : QObject(parent)
    , m_workspace(workspace)
{
    auto controller = m_workspace ? m_workspace->transientTileController() : nullptr;
    if (controller) {
        connect(controller, &TransientTileController::treeChanged, this, &TransientTilingApi::treeChanged);
        connect(controller, &TransientTileController::workspaceLayoutMismatch, this, &TransientTilingApi::workspaceLayoutMismatch);
        connect(controller, &TransientTileController::workspaceLayoutSettled, this, &TransientTilingApi::workspaceLayoutSettled);
    }
}

TransientTilingApi::~TransientTilingApi() = default;

// ------------------------------------------------------------------ the writer

QString TransientTilingApi::registerProvider(QObject *provider)
{
    auto writer = m_workspace ? m_workspace->placementWriter() : nullptr;
    if (!writer || !provider) {
        return QString();
    }
    const auto token = writer->registerProvider(provider);
    return token.isNull() ? QString() : token.toString();
}

bool TransientTilingApi::trackWindow(Window *window, const QString &key)
{
    const QPointer<TransientPlacementWriter> writer(m_workspace ? m_workspace->placementWriter() : nullptr);
    if (!writer || !window || window->isDeleted() || window->isUnmanaged() || window->isSpecialWindow()
        || !window->isNormalWindow() || window->isTransient()) {
        return false;
    }
    const QString expectedKey = TransientTileController::placementKey(window);
    if (expectedKey.isEmpty() || (!key.isEmpty() && key != expectedKey)) {
        return false;
    }
    const QUuid id = window->internalId();
    // Tracking reports a key conflict before it returns, and the conflict's handlers run then.
    const QPointer<Window> guard(window);
    if (!writer->trackWindow(id, expectedKey)) {
        return false;
    }
    if (!writer) {
        return false;
    }
    if (!guard) {
        writer->forgetWindow(id);
        return false;
    }
    // The binding ends with the window. Only an ownership removes its own window's record, and
    // a key has one window at a reservation: a window that closed without ever being admitted
    // would stay bound and refuse the app's next window as its conflict. At the QObject's
    // destruction, like the ownership's own cleanup, so the provider's close record still
    // finds the window.
    connect(window, &QObject::destroyed, writer.data(), [writer, id]() {
        if (writer && !writer->forgetWindow(id) && !writer->windowBinding(id).isEmpty()) {
            qCWarning(KWIN_CORE) << "Failed to remove transient placement tracking for" << id;
        }
    });
    return true;
}

QString TransientTilingApi::windowBinding(Window *window)
{
    auto writer = m_workspace ? m_workspace->placementWriter() : nullptr;
    if (!writer || !window) {
        return QString();
    }
    return writer->windowBinding(window->internalId());
}

int TransientTilingApi::record(const QString &token, int revision, Window *window,
                               const QRectF &frame, int eventSequence, int origin)
{
    auto writer = m_workspace ? m_workspace->placementWriter() : nullptr;
    if (!writer || !window) {
        return -1;
    }
    const auto provider = parseCanonicalToken(token);
    if (provider.isNull()) {
        return -1;
    }
    if (revision < 0) {
        return static_cast<int>(TransientPlacementWriter::Result::StaleRevision);
    }
    if (eventSequence < 0) {
        return static_cast<int>(TransientPlacementWriter::Result::OutdatedEvent);
    }
    TransientPlacementWriter::Update update;
    update.window = window->internalId();
    update.frame = frame;
    update.eventSequence = static_cast<quint64>(eventSequence);
    update.origin = static_cast<Origin>(origin);
    return static_cast<int>(writer->record(provider, static_cast<quint64>(revision), update));
}

QVariantMap TransientTilingApi::snapshot()
{
    auto writer = m_workspace ? m_workspace->placementWriter() : nullptr;
    if (!writer) {
        return {};
    }
    const auto snap = writer->snapshot();
    QVariantMap out;
    QVariantMap entries;
    for (auto it = snap.entries.constBegin(); it != snap.entries.constEnd(); ++it) {
        const auto &r = it.value();
        entries.insert(it.key(), QVariantMap{
                                     {QStringLiteral("x"), r.x()},
                                     {QStringLiteral("y"), r.y()},
                                     {QStringLiteral("width"), r.width()},
                                     {QStringLiteral("height"), r.height()},
                                 });
    }
    out.insert(QStringLiteral("entries"), entries);
    out.insert(QStringLiteral("mapRevision"), static_cast<qlonglong>(snap.mapRevision));
    out.insert(QStringLiteral("providerRevision"), static_cast<qlonglong>(snap.providerRevision));
    return out;
}

// ------------------------------------------------------------------ the controller

QVariantMap TransientTilingApi::createTile(LogicalOutput *output, VirtualDesktop *desktop,
                                           const QRectF &relativeRect)
{
    const QPointer<TransientTileController> controller(m_workspace ? m_workspace->transientTileController() : nullptr);
    QVariantMap out;
    if (!controller || !output || !desktop) {
        out.insert(QStringLiteral("result"), -1);
        out.insert(QStringLiteral("generation"), 0);
        return out;
    }
    auto manager = m_workspace->tileManager(output);
    if (!manager) {
        out.insert(QStringLiteral("result"), -1);
        out.insert(QStringLiteral("generation"), 0);
        return out;
    }
    const auto result = controller->createTree(manager, desktop, relativeRect);
    out.insert(QStringLiteral("result"), static_cast<int>(result));
    out.insert(QStringLiteral("generation"),
               result == TransientTileController::Result::Accepted && controller
                   ? static_cast<int>(controller->generation())
                   : 0);
    return out;
}

int TransientTilingApi::admitTile(int generation, Window *window, const QString &key,
                                  const QString &providerToken)
{
    const QPointer<TransientTileController> controller(m_workspace ? m_workspace->transientTileController() : nullptr);
    auto writer = m_workspace ? m_workspace->placementWriter() : nullptr;
    if (!controller || !writer || !window || generation <= 0) {
        return -1;
    }
    const auto snap = writer->snapshot();
    const auto result = controller->admit(
        static_cast<quint64>(generation),
        window,
        writer,
        parseCanonicalToken(providerToken),
        key.isEmpty() ? TransientTileController::placementKey(window) : key,
        snap.providerRevision,
        snap.mapRevision);
    if (result == TransientTileController::Result::Accepted && controller) {
        endTreeWhenVacated(controller);
    }
    return static_cast<int>(result);
}

bool TransientTilingApi::enableLayoutTransitions(int generation, const QString &providerToken)
{
    auto controller = m_workspace ? m_workspace->transientTileController() : nullptr;
    const QUuid provider = parseCanonicalToken(providerToken);
    return controller && generation > 0 && !provider.isNull()
        && controller->enableLayoutTransitions(static_cast<quint64>(generation), provider);
}

bool TransientTilingApi::restoreLayoutMasterWindow(int generation, Window *window, const QString &providerToken)
{
    auto controller = m_workspace ? m_workspace->transientTileController() : nullptr;
    const QUuid provider = parseCanonicalToken(providerToken);
    return controller && generation > 0 && !provider.isNull()
        && controller->restoreLayoutMasterWindow(static_cast<quint64>(generation), window, provider);
}

bool TransientTilingApi::restoreLayoutStackWindow(int generation, Window *window, const QRectF &frame, const QString &providerToken)
{
    auto controller = m_workspace ? m_workspace->transientTileController() : nullptr;
    const QUuid provider = parseCanonicalToken(providerToken);
    return controller && generation > 0 && !provider.isNull()
        && controller->restoreLayoutStackWindow(static_cast<quint64>(generation), window, frame, provider);
}

int TransientTilingApi::placeStackWindow(int generation, Window *window, const QRectF &cell,
                                         const QString &providerToken)
{
    auto controller = m_workspace ? m_workspace->transientTileController() : nullptr;
    if (!controller || generation <= 0) {
        return -1;
    }
    return static_cast<int>(controller->placeStackWindow(static_cast<quint64>(generation), window, cell, parseCanonicalToken(providerToken)));
}

namespace
{

int applyWorkspaceLayoutWithRevision(Workspace *workspace, LogicalOutput *output, VirtualDesktop *desktop,
                                     const QVariantList &cells, bool restore, const QString &providerToken,
                                     quint64 *revisionOut)
{
    auto *controller = workspace ? workspace->transientTileController() : nullptr;
    auto *writer = workspace ? workspace->placementWriter() : nullptr;
    const QUuid provider = parseCanonicalToken(providerToken);
    if (!controller || !writer || provider.isNull() || !writer->isProviderRegistered(provider)) {
        return static_cast<int>(TransientTileController::Result::Refused);
    }
    if (!output || !desktop || !workspace->outputs().contains(output)
        || !VirtualDesktopManager::self()->desktops().contains(desktop)) {
        return static_cast<int>(TransientTileController::Result::InvalidContext);
    }
    if (cells.size() > workspace->windows().size()) {
        return static_cast<int>(TransientTileController::Result::Ineligible);
    }
    QList<TransientTileController::WorkspaceFrame> frames;
    frames.reserve(cells.size());
    for (const auto &cell : cells) {
        const auto entry = cell.toMap();
        const QUuid id(entry.value(QStringLiteral("id")).toString());
        const auto frame = entry.value(QStringLiteral("frame"));
        if (id.isNull() || !frame.canConvert<QRectF>()) {
            return static_cast<int>(TransientTileController::Result::InvalidGeometry);
        }
        frames.push_back({id, frame.toRectF()});
    }
    return static_cast<int>(controller->applyWorkspaceLayout(output, desktop, frames, restore, provider, revisionOut));
}

} // namespace

int TransientTilingApi::applyWorkspaceLayout(LogicalOutput *output, VirtualDesktop *desktop, const QVariantList &cells,
                                             bool restore, const QString &providerToken)
{
    return applyWorkspaceLayoutWithRevision(m_workspace, output, desktop, cells, restore, providerToken, nullptr);
}

QVariantMap TransientTilingApi::applyWorkspaceLayoutDetailed(LogicalOutput *output, VirtualDesktop *desktop, const QVariantList &cells,
                                                             bool restore, const QString &providerToken)
{
    quint64 revision = 0;
    const int result = applyWorkspaceLayoutWithRevision(m_workspace, output, desktop, cells, restore, providerToken, &revision);
    return {
        {QStringLiteral("result"), result},
        {QStringLiteral("revision"), result == 0 ? static_cast<qlonglong>(revision) : 0},
    };
}

int TransientTilingApi::workspaceLayoutStatus(qulonglong revision) const
{
    return m_workspace && m_workspace->transientTileController()
        ? m_workspace->transientTileController()->workspaceLayoutStatus(revision)
        : -1;
}

QSizeF TransientTilingApi::workspaceLayoutMinimum(Window *window) const
{
    return TransientTileController::workspaceLayoutMinimum(window);
}

bool TransientTilingApi::announceWorkspaceOverflow(Window *window, LogicalOutput *output, VirtualDesktop *desktop,
                                                   const QString &providerToken)
{
    const QUuid provider = parseCanonicalToken(providerToken);
    const QPointer<Workspace> workspace(m_workspace);
    const QPointer<Window> targetWindow(window);
    const QPointer<LogicalOutput> targetOutput(output);
    const QPointer<VirtualDesktop> targetDesktop(desktop);
    const auto current = [workspace, provider, targetWindow, targetOutput, targetDesktop]() {
        const auto writer = workspace ? workspace->placementWriter() : nullptr;
        const auto vds = VirtualDesktopManager::self();
        return writer && writer->isProviderRegistered(provider) && targetWindow && targetOutput && targetDesktop && vds
            && workspace->outputs().contains(targetOutput) && vds->desktops().contains(targetDesktop)
            && !targetWindow->isDeleted() && targetWindow->isOnCurrentActivity()
            && targetWindow->isOnDesktop(targetDesktop) && targetWindow->moveResizeOutput() == targetOutput;
    };
    if (provider.isNull() || !current()) {
        return false;
    }

#if KWIN_BUILD_NOTIFICATIONS
    if (m_overflowNotification) {
        QPointer<KNotification> previous = m_overflowNotification;
        m_overflowNotification.clear();
        previous->close();
        if (previous) {
            previous->deleteLater();
        }
    }
    auto notification = new KNotification(QStringLiteral("notification"), KNotification::CloseOnTimeout, workspace.data());
    m_overflowNotification = notification;
    notification->setComponentName(QStringLiteral("plasma_workspace"));
    notification->setIconName(QStringLiteral("preferences-system-windows"));
    notification->setTitle(i18n("Workspace Layout"));
    notification->setText(i18n("The new window opened on %1.", targetDesktop->name().toHtmlEscaped()));
    auto action = notification->addAction(i18n("Switch to Desktop"));
    connect(action, &KNotificationAction::activated, workspace.data(), [workspace, current, targetWindow, targetOutput, targetDesktop]() {
        if (!current()) {
            return;
        }
        VirtualDesktopManager::self()->setCurrent(targetDesktop, targetOutput);
        if (current()) {
            workspace->activateWindow(targetWindow, true);
        }
    });
    notification->sendEvent();
    return true;
#else
    return false;
#endif
}

QVariantMap TransientTilingApi::resizeMasterWidth(int generation, Window *window, qreal relativeWidth,
                                                  const QString &providerToken)
{
    auto controller = m_workspace ? m_workspace->transientTileController() : nullptr;
    if (!controller || generation <= 0) {
        return {{QStringLiteral("result"), -1}};
    }
    // Only the exact text registerProvider returned: QUuid also reads other spellings of the
    // identifier, and a null one is refused.
    const QUuid parsed = parseCanonicalToken(providerToken);
    // The reply is built from the returned value alone: the request's notifications may have
    // ended the controller's tree, the window or the provider.
    const auto reply = controller->setOwnedWidthForProvider(static_cast<quint64>(generation), window, relativeWidth, parsed);
    QVariantMap out{{QStringLiteral("result"), static_cast<int>(reply.result)}};
    if (reply.result == TransientTileController::Result::Accepted && reply.target) {
        out.insert(QStringLiteral("target"), QVariantMap{
                                                 {QStringLiteral("x"), reply.target->x()},
                                                 {QStringLiteral("y"), reply.target->y()},
                                                 {QStringLiteral("width"), reply.target->width()},
                                                 {QStringLiteral("height"), reply.target->height()},
                                             });
    }
    return out;
}

void TransientTilingApi::endTreeWhenVacated(TransientTileController *controller)
{
    // The tree exists for its one window, and the tiler reads a native teardown from
    // treeChanged with no live tree. The controller keeps an emptied tree - a release of the
    // window (its close, the explicit restore, a retired provider, a key conflict) is not the
    // tree's end - so the tree is ended here once its window has left. Queued: the release
    // that vacated the leaf is still on the stack when the leaf reports it.
    disconnect(m_vacated);
    const quint64 generation = controller->generation();
    Tile *leaf = controller->tile();
    if (!generation || !leaf) {
        return;
    }
    m_vacated = connect(leaf, &Tile::windowRemoved, this, [this, generation]() {
        endVacatedTree(generation);
    }, Qt::QueuedConnection);
}

void TransientTilingApi::endVacatedTree(quint64 generation)
{
    auto controller = m_workspace && m_workspace == Workspace::self() ? m_workspace->transientTileController() : nullptr;
    if (controller && controller->generation() == generation && controller->tile() && controller->tile()->windows().isEmpty()) {
        controller->clearTree(generation);
    }
}

int TransientTilingApi::releaseTile(int generation)
{
    auto controller = m_workspace ? m_workspace->transientTileController() : nullptr;
    if (!controller || generation <= 0) {
        return -1;
    }
    return static_cast<int>(controller->clearTree(static_cast<quint64>(generation)));
}

void TransientTilingApi::restoreWindow(Window *window)
{
    if (m_workspace && window && !window->isDeleted()) {
        m_workspace->performWindowOperation(window, Options::UntileOrRestoreOp);
    }
}

int TransientTilingApi::settleWindow(Window *window, const QString &providerToken)
{
    if (!m_workspace || !window || window->isDeleted()) {
        return -1;
    }
    return static_cast<int>(window->settleReleasedTransientOwnership(parseCanonicalToken(providerToken)));
}

QRectF TransientTilingApi::floatingFrame(Window *window) const
{
    if (!m_workspace || !window || window->isDeleted()) {
        return {};
    }
    return QRectF(window->transientFloatingFrame());
}

QRectF TransientTilingApi::masterWindowRect() const
{
    auto controller = m_workspace ? m_workspace->transientTileController() : nullptr;
    if (!controller || !controller->tile()) {
        return {};
    }
    return controller->tile()->windowGeometry();
}

bool TransientTilingApi::hasTree() const
{
    auto controller = m_workspace ? m_workspace->transientTileController() : nullptr;
    return controller && controller->rootTile();
}

int TransientTilingApi::generation() const
{
    auto controller = m_workspace ? m_workspace->transientTileController() : nullptr;
    return controller ? static_cast<int>(controller->generation()) : 0;
}

} // namespace KWin

#include "moc_transienttilingapi.cpp"
