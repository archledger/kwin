/*
    SPDX-FileCopyrightText: 2026 Wisbendji Fimerlus <archledger236@gmail.com>
    SPDX-License-Identifier: GPL-2.0-or-later
*/

#pragma once

#include "core/rect.h"
#include "window.h"
#include <kwin_export.h>

#include <QObject>
#include <QPointer>
#include <QUuid>

#include <optional>

namespace KWin
{

class Tile;
class TileManager;
class TransientTile;
class TransientPlacementWriter;
class VirtualDesktop;
class Window;

// Internal native authority; no scripting API or production instance is exposed yet.
class KWIN_EXPORT TransientTileController : public QObject
{
    Q_OBJECT

public:
    enum class Result {
        Accepted,
        InvalidContext,
        InvalidGeometry,
        Busy,
        StaleGeneration,
        GenerationExhausted,
        Superseded,
        Ineligible,
        Refused,
    };

    // The owned width request's result and, only when Accepted, the managed frame it asked for.
    struct OwnedWidthResult
    {
        Result result;
        std::optional<RectF> target;
    };

    explicit TransientTileController(QObject *parent = nullptr);
    ~TransientTileController() override;

    Result createTree(TileManager *manager, VirtualDesktop *desktop, const RectF &geometry);
    Result setGeometry(quint64 generation, const RectF &geometry);
    // Changes the admitted leaf's width. Accepted does not imply a matching client commit.
    Result setOwnedWidth(quint64 generation, Window *window, qreal relativeWidth);
    // The same request for the provider that admitted the window; any other provider is Refused.
    OwnedWidthResult setOwnedWidthForProvider(quint64 generation, Window *window, qreal relativeWidth, const QUuid &provider);
    Result clearTree(quint64 generation);
    Result admit(quint64 generation, Window *window, TransientPlacementWriter *writer, const QUuid &provider,
                 const QString &key, quint64 providerRevision, quint64 mapRevision);
    Result placeStackWindow(quint64 generation, Window *window, const RectF &cell, const QUuid &provider);
    bool enableLayoutTransitions(quint64 generation, const QUuid &provider);
    bool layoutTransitionTreeIsCurrent(quint64 generation) const;
    bool restoreLayoutMasterWindow(quint64 generation, Window *window, const QUuid &provider);
    bool restoreLayoutStackWindow(quint64 generation, Window *window, const RectF &frame, const QUuid &provider);
    struct WorkspaceFrame
    {
        QUuid id;
        RectF frame;
    };
    Result applyWorkspaceLayout(LogicalOutput *output, VirtualDesktop *desktop, const QList<WorkspaceFrame> &frames,
                                bool restore, const QUuid &provider, quint64 *revisionOut = nullptr);
    static QSizeF workspaceLayoutMinimum(Window *window);
    quint64 workspaceLayoutRevision() const
    {
        return m_workspaceLayoutRevision;
    }
    int workspaceLayoutStatus(qulonglong revision) const;
    bool hasAutomaticWorkspaceLayout(const Window *window) const;

    quint64 generation() const;
    Tile *rootTile() const;
    Tile *tile() const;

    // The key a window's placement record is filed under, which admission requires: its desktop
    // file's basename minus .desktop, else its resource class, lowercased.
    static QString placementKey(Window *window);

Q_SIGNALS:
    void treeChanged();
    void workspaceLayoutMismatch(qulonglong revision, const QRectF &frame);
    void workspaceLayoutSettled(qulonglong revision);

private:
    friend class XdgSurfaceWindow;
    friend class XdgToplevelWindow;
    struct WorkspaceEntry
    {
        QPointer<Window> window;
        quint64 geometryGeneration;
        quint64 revision;
        RectF target;
        bool restore;
        bool acknowledged = false;
        QMetaObject::Connection destroyed;
        QMetaObject::Connection closed;
        QMetaObject::Connection minimizedChanged;
        QMetaObject::Connection fullScreenChanged;
        QMetaObject::Connection maximizedChanged;
    };
    struct WorkspaceLayoutBatch
    {
        QSet<QUuid> pending;
        int status = 0; // Pending, settled, mismatched, superseded.
        QMetaObject::Connection providerRetired;
    };
    struct AutomaticWorkspaceEntry
    {
        quint64 geometryGeneration = 0;
        QMetaObject::Connection destroyed;
    };
    quint64 m_workspaceLayoutRevision = 0;
    QMap<quint64, WorkspaceLayoutBatch> m_workspaceLayoutBatches;
    QHash<QUuid, WorkspaceEntry> m_workspaceLayoutEntries;
    QHash<QUuid, AutomaticWorkspaceEntry> m_automaticWorkspaceLayouts;

    void setAutomaticWorkspaceLayout(Window *window, quint64 geometryGeneration);
    void clearAutomaticWorkspaceLayout(const QUuid &id);
    void trackWorkspaceLayoutWindow(Window *window, quint64 geometryGeneration, const RectF &target, bool restore);
    void clearWorkspaceLayoutEntry(const QUuid &id, quint64 revision);
    void settleWorkspaceLayoutWindow(const QUuid &id, bool queuedSignal = false);
    void cancelWorkspaceLayoutBatch(quint64 revision);
    void commitWorkspaceLayout(Window *window, const QRectF &frame, bool acknowledged, bool hasBuffer,
                               const Window::GeometryRequestOrigin &origin);
    std::optional<RectF> pendingWorkspaceLayoutTarget(const Window *window, const Window::GeometryRequestOrigin &origin) const;
    void pruneWorkspaceLayoutPending(quint64 revision, bool queuedSignal = false);
    friend class TransientTile;
    friend class Window;
    class Mutation;
    class Request;
    class Release;

    OwnedWidthResult resizeOwnedWidth(quint64 generation, Window *window, qreal relativeWidth, const QUuid *provider);
    void resetTree();
    void nodeAboutToBeDestroyed(TransientTile *node);
    bool admissionCurrent(Window *window, quint64 generation) const;
    // With a result, the release's own writes are inside a checkpoint taken before its
    // notifications and validated once after its finalization; see Window::revokeTransientOwnership.
    bool releaseWindow(Window *window, quint64 generation, Window::AssignmentStepResult *guarded = nullptr);
    void clearAdmission();

    QPointer<TransientTile> m_root;
    QPointer<TransientTile> m_tile;
    QPointer<TileManager> m_manager;
    QPointer<VirtualDesktop> m_desktop;
    QMetaObject::Connection m_managerDestroyed;
    QMetaObject::Connection m_desktopDestroyed;
    QMetaObject::Connection m_windowClosed;
    QMetaObject::Connection m_providerRetired;
    QMetaObject::Connection m_keyConflict;
    QPointer<Window> m_window;
    QString m_key;
    QString m_activity;
    quint64 m_ownershipGeneration = 0;
    bool m_membershipPublished = false;
    quint64 m_generation = 0;
    QUuid m_layoutTransitionProvider;
    bool m_mutating = false;
    bool m_shuttingDown = false;
};

} // namespace KWin
