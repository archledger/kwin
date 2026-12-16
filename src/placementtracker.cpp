/*
    KWin - the KDE window manager
    This file is part of the KDE project.

    SPDX-FileCopyrightText: 2022 Xaver Hugl <xaver.hugl@gmail.com>

    SPDX-License-Identifier: GPL-2.0-or-later
*/
#include "placementtracker.h"
#include "core/output.h"
#include "tiles/transienttilecontroller.h"
#include "window.h"
#include "workspace.h"

#include <QPointer>
#include <QScopeGuard>

namespace KWin
{

PlacementTracker::PlacementTracker(Workspace *workspace)
    : m_workspace(workspace)
{
}

PlacementTracker::WindowData PlacementTracker::dataForWindow(Window *window) const
{
    return WindowData{
        .outputUuid = window->moveResizeOutput() ? window->moveResizeOutput()->uuid() : QString(),
        .geometry = window->moveResizeGeometry(),
        .maximize = window->requestedMaximizeMode(),
        .quickTile = window->requestedQuickTileMode(),
        .geometryRestore = window->geometryRestore(),
        .fullscreen = window->isRequestedFullScreen(),
        .fullscreenGeometryRestore = window->fullscreenGeometryRestore(),
        .interactiveMoveResizeCount = window->interactiveMoveResizeCount(),
    };
}

// The ownership-aware capture filter (docs/NT03-RESTORATION-SPEC.md's automatic-vs-user
// distinction): while any transient-ownership record lives on the window, its geometry and
// mode changes are the owner's automatic placement. The tracker keeps the last user placement
// instead, so a layout flip replays the floating frame, never the automatic tile rectangle.
// The restore-field savers stay unfiltered: the ownership writes the floating frame there
// deliberately. The interaction counter only moves on user intent, which revokes ownership
// first, so it needs no filter.
static bool trackedPlacementIsAutomatic(const Window *window)
{
    return window->hasTransientOwnershipRecord();
}

static bool trackedGeometryIsAutomatic(const Workspace *workspace, const Window *window)
{
    const auto *controller = workspace ? workspace->transientTileController() : nullptr;
    return trackedPlacementIsAutomatic(window)
        || window->hasAutomaticStackPlacement()
        || (controller && controller->hasAutomaticWorkspaceLayout(window));
}

void PlacementTracker::add(Window *window)
{
    if (window->isUnmanaged() || window->isAppletPopup() || window->isSpecialWindow()) {
        return;
    }
    connect(window, &Window::frameGeometryChanged, this, [this, window]() {
        saveGeometry(window);
    });
    connect(window, &Window::maximizedChanged, this, [this, window]() {
        saveMaximize(window);
    });
    connect(window, &Window::quickTileModeChanged, this, [this, window]() {
        saveQuickTile(window);
    });
    connect(window, &Window::fullScreenChanged, this, [this, window]() {
        saveFullscreen(window);
    });
    connect(window, &Window::interactiveMoveResizeFinished, this, [this, window]() {
        saveInteractionCounter(window);
    });
    connect(window, &Window::maximizeGeometryRestoreChanged, this, [this, window]() {
        saveMaximizeGeometryRestore(window);
    });
    connect(window, &Window::fullscreenGeometryRestoreChanged, this, [this, window]() {
        saveFullscreenGeometryRestore(window);
    });
    if (!trackedGeometryIsAutomatic(m_workspace, window)) {
        WindowData data = dataForWindow(window);
        m_data[m_currentKey][window] = data;
    }
    m_savedWindows.push_back(window);
}

void PlacementTracker::remove(Window *window)
{
    m_lastRestoreData.remove(window);
    if (m_savedWindows.contains(window)) {
        disconnect(window, nullptr, this, nullptr);
        for (auto &dataMap : m_data) {
            dataMap.remove(window);
        }
        m_savedWindows.removeOne(window);
    }
}

void PlacementTracker::restore(const QString &key)
{
    if (key == m_currentKey) {
        return;
    }
    const QString oldKey = m_currentKey;
    const auto outputs = m_workspace->outputs();

    QList<QPointer<Window>> snapshot;
    snapshot.reserve(m_savedWindows.size());
    for (Window *window : std::as_const(m_savedWindows)) {
        snapshot.append(window);
    }

    inhibit();
    const auto restoreGuard = qScopeGuard([this]() {
        uninhibit();
    });
    for (const QPointer<Window> &guarded : std::as_const(snapshot)) {
        Window *window = guarded.data();
        if (!window || window->isDeleted() || !m_savedWindows.contains(window)) {
            continue;
        }
        window->ref();
        const auto lifetime = qScopeGuard([window]() {
            window->unref();
        });

        const auto &dataMap = m_data[key];
        const auto it = dataMap.find(window);
        // A mode or interaction may have been saved before the first ordinary geometry.
        if (it != dataMap.end() && it->geometry.isValid()) {
            const WindowData newData = it.value();

            const auto checkQuickTileMode = [window](QuickTileMode oldMode) {
                if (window->requestedQuickTileMode() == oldMode) {
                    return true;
                }
                // custom-tiled windows lose their quick tile mode when the output they're on is unplugged
                // TODO find some nicer way of handling this?
                return window->requestedQuickTileMode() == QuickTileFlag::None && oldMode == QuickTileFlag::Custom;
            };

            // don't touch windows where the user intentionally changed their state
            bool shouldRestore = window->interactiveMoveResizeCount() == newData.interactiveMoveResizeCount
                && window->requestedMaximizeMode() == newData.maximize
                && checkQuickTileMode(newData.quickTile)
                && window->isFullScreen() == newData.fullscreen;
            if (!shouldRestore) {
                // the logic above can have false negatives if PlacementTracker changed the window state
                // to prevent that, also restore if the window still has the same state from that
                if (const auto lastIt = m_lastRestoreData.find(window); lastIt != m_lastRestoreData.end()) {
                    shouldRestore = window->interactiveMoveResizeCount() == lastIt->interactiveMoveResizeCount
                        && window->requestedMaximizeMode() == lastIt->maximize
                        && checkQuickTileMode(lastIt->quickTile)
                        && window->isFullScreen() == lastIt->fullscreen
                        && window->moveResizeOutput()
                        && window->moveResizeOutput()->uuid() == lastIt->outputUuid;
                }
            }
            if (!shouldRestore) {
                // restore anyways if the output the window was on got removed
                const auto &oldDataMap = m_data[oldKey];
                if (const auto oldData = oldDataMap.find(window); oldData != oldDataMap.end()) {
                    shouldRestore = std::none_of(outputs.begin(), outputs.end(), [&oldData](const auto output) {
                        return output->uuid() == oldData->outputUuid;
                    });
                }
            }
            if (shouldRestore) {
                const auto alive = [&]() {
                    return guarded && !window->isDeleted() && m_savedWindows.contains(window);
                };
                window->setQuickTileMode(newData.quickTile, newData.geometry.center());
                if (!alive()) {
                    continue;
                }
                window->setMaximize(newData.maximize & MaximizeMode::MaximizeVertical, newData.maximize & MaximizeMode::MaximizeHorizontal);
                if (!alive()) {
                    continue;
                }
                window->setFullScreen(newData.fullscreen);
                if (!alive()) {
                    continue;
                }
                window->moveResize(newData.geometry);
                if (!alive()) {
                    continue;
                }
                window->setGeometryRestore(newData.geometryRestore);
                if (!alive()) {
                    continue;
                }
                window->setFullscreenGeometryRestore(newData.fullscreenGeometryRestore);
                if (!alive()) {
                    continue;
                }
                m_lastRestoreData[window] = dataForWindow(window);
            }
        }
        // ensure data in current map is always up to date
        if (guarded && !window->isDeleted() && m_savedWindows.contains(window) && !trackedGeometryIsAutomatic(m_workspace, window)) {
            m_data[key][window] = dataForWindow(window);
        }
    }
    m_currentKey = key;
}

void PlacementTracker::init(const QString &key)
{
    m_currentKey = key;
}

void PlacementTracker::saveGeometry(Window *window)
{
    if (m_inhibitCount == 0 && !trackedGeometryIsAutomatic(m_workspace, window)) {
        auto &data = m_data[m_currentKey][window];
        if (!data.geometry.isValid()) {
            // A new layout first seen with a stack cell need not have a placement yet.
            data = dataForWindow(window);
        } else {
            data.geometry = window->moveResizeGeometry();
            data.outputUuid = window->moveResizeOutput() ? window->moveResizeOutput()->uuid() : QString();
        }
    }
}

void PlacementTracker::saveInteractionCounter(Window *window)
{
    if (m_inhibitCount == 0) {
        m_data[m_currentKey][window].interactiveMoveResizeCount = window->interactiveMoveResizeCount();
    }
}

void PlacementTracker::saveMaximize(Window *window)
{
    if (m_inhibitCount == 0 && !trackedPlacementIsAutomatic(window)) {
        auto &data = m_data[m_currentKey][window];
        data.maximize = window->maximizeMode();
    }
}

void PlacementTracker::saveQuickTile(Window *window)
{
    if (m_inhibitCount == 0 && !trackedPlacementIsAutomatic(window)) {
        auto &data = m_data[m_currentKey][window];
        data.quickTile = window->quickTileMode();
    }
}

void PlacementTracker::saveFullscreen(Window *window)
{
    if (m_inhibitCount == 0 && !trackedPlacementIsAutomatic(window)) {
        auto &data = m_data[m_currentKey][window];
        data.fullscreen = window->isFullScreen();
    }
}

void PlacementTracker::saveMaximizeGeometryRestore(Window *window)
{
    if (m_inhibitCount == 0) {
        auto &data = m_data[m_currentKey][window];
        data.geometryRestore = window->geometryRestore();
    }
}

void PlacementTracker::saveFullscreenGeometryRestore(Window *window)
{
    if (m_inhibitCount == 0) {
        auto &data = m_data[m_currentKey][window];
        data.fullscreenGeometryRestore = window->fullscreenGeometryRestore();
    }
}

void PlacementTracker::inhibit()
{
    m_inhibitCount++;
}

void PlacementTracker::uninhibit()
{
    Q_ASSERT(m_inhibitCount > 0);
    m_inhibitCount--;
}

}

#include "moc_placementtracker.cpp"
