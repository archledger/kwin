/*
    SPDX-FileCopyrightText: 2026 Wisbendji Fimerlus <archledger236@gmail.com>
    SPDX-License-Identifier: GPL-2.0-or-later
*/

#include "transienttilingapi.h"

#include "options.h"
#include "tiles/tile.h"
#include "tiles/tilemanager.h"
#include "utils/common.h"
#include "virtualdesktops.h"
#include "window.h"
#include "workspace.h"

namespace KWin
{

using Origin = TransientPlacementWriter::Origin;

TransientTilingApi::TransientTilingApi(Workspace *workspace, QObject *parent)
    : QObject(parent)
    , m_workspace(workspace)
{
    auto controller = workspace->transientTileController();
    if (controller) {
        connect(controller, &TransientTileController::treeChanged, this, &TransientTilingApi::treeChanged);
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
    return token.toString();
}

bool TransientTilingApi::trackWindow(Window *window, const QString &key)
{
    auto writer = m_workspace ? m_workspace->placementWriter() : nullptr;
    if (!writer || !window) {
        return false;
    }
    const QUuid id = window->internalId();
    // Tracking reports a key conflict before it returns, and the conflict's handlers run then.
    const QPointer<Window> guard(window);
    if (!writer->trackWindow(id, key.isEmpty() ? TransientTileController::placementKey(window) : key)) {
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
    connect(window, &QObject::destroyed, writer, [writer, id]() {
        if (!writer->forgetWindow(id) && !writer->windowBinding(id).isEmpty()) {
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
    const auto provider = QUuid(token);
    if (provider.isNull()) {
        return -1;
    }
    TransientPlacementWriter::Update update;
    update.window = window->internalId();
    update.frame = frame;
    update.eventSequence = eventSequence;
    update.origin = static_cast<Origin>(origin);
    return static_cast<int>(writer->record(provider, revision, update));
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
    auto controller = m_workspace ? m_workspace->transientTileController() : nullptr;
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
    out.insert(QStringLiteral("generation"), static_cast<int>(controller->generation()));
    return out;
}

int TransientTilingApi::admitTile(int generation, Window *window, const QString &key,
                                  const QString &providerToken)
{
    auto controller = m_workspace ? m_workspace->transientTileController() : nullptr;
    auto writer = m_workspace ? m_workspace->placementWriter() : nullptr;
    if (!controller || !writer || !window) {
        return -1;
    }
    const auto snap = writer->snapshot();
    const auto result = controller->admit(
        generation,
        window,
        writer,
        QUuid(providerToken),
        key.isEmpty() ? TransientTileController::placementKey(window) : key,
        snap.providerRevision,
        snap.mapRevision);
    if (result == TransientTileController::Result::Accepted) {
        endTreeWhenVacated(controller);
    }
    return static_cast<int>(result);
}

bool TransientTilingApi::enableLayoutTransitions(int generation, const QString &providerToken)
{
    auto controller = m_workspace ? m_workspace->transientTileController() : nullptr;
    const QUuid provider(providerToken);
    return controller && generation > 0 && provider.toString() == providerToken
        && controller->enableLayoutTransitions(generation, provider);
}

bool TransientTilingApi::restoreLayoutMasterWindow(int generation, Window *window, const QString &providerToken)
{
    auto controller = m_workspace ? m_workspace->transientTileController() : nullptr;
    const QUuid provider(providerToken);
    return controller && generation > 0 && provider.toString() == providerToken
        && controller->restoreLayoutMasterWindow(generation, window, provider);
}

bool TransientTilingApi::restoreLayoutStackWindow(int generation, Window *window, const QRectF &frame, const QString &providerToken)
{
    auto controller = m_workspace ? m_workspace->transientTileController() : nullptr;
    const QUuid provider(providerToken);
    return controller && generation > 0 && provider.toString() == providerToken
        && controller->restoreLayoutStackWindow(generation, window, frame, provider);
}

int TransientTilingApi::placeStackWindow(int generation, Window *window, const QRectF &cell,
                                         const QString &providerToken)
{
    auto controller = m_workspace ? m_workspace->transientTileController() : nullptr;
    if (!controller || generation <= 0) {
        return -1;
    }
    return static_cast<int>(controller->placeStackWindow(generation, window, cell, QUuid(providerToken)));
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
    const QUuid parsed(providerToken);
    // The reply is built from the returned value alone: the request's notifications may have
    // ended the controller's tree, the window or the provider.
    const auto reply = controller->setOwnedWidthForProvider(generation, window, relativeWidth,
                                                            parsed.toString() == providerToken ? parsed : QUuid());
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
    // The live Workspace, not the one this facade was created for: the call is queued and can
    // arrive during the compositor's teardown.
    auto controller = Workspace::self() ? Workspace::self()->transientTileController() : nullptr;
    if (controller && controller->generation() == generation && controller->tile() && controller->tile()->windows().isEmpty()) {
        controller->clearTree(generation);
    }
}

int TransientTilingApi::releaseTile(int generation)
{
    auto controller = m_workspace ? m_workspace->transientTileController() : nullptr;
    if (!controller) {
        return -1;
    }
    return static_cast<int>(controller->clearTree(generation));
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
    return static_cast<int>(window->settleReleasedTransientOwnership(QUuid(providerToken)));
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
