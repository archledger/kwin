/*
    SPDX-FileCopyrightText: 2021 Vlad Zahorodnii <vlad.zahorodnii@kde.org>

    SPDX-License-Identifier: GPL-2.0-or-later
*/

#include "kwin_wayland_test.h"

#include "backends/virtual/virtual_backend.h"
#include "core/output.h"
#include "core/outputbackend.h"
#include "core/outputconfiguration.h"
#include "core/session.h"
#include "outputconfigurationstore.h"
#include "pointer_input.h"
#include "scene/windowitem.h"
#include "scripting/scripting.h"
#include "scripting/transienttilingapi.h"
#include "scripting/workspace_wrapper.h"
#include "tiles/tilemanager.h"
#include "tiles/transientplacementwriter.h"
#include "tiles/transienttilecontroller.h"
#include "utils/orientationsensor.h"
#include "wayland_server.h"
#include "window.h"
#include "workspace.h"

#include <KWayland/Client/surface.h>

#include <QScopeGuard>

#if KWIN_BUILD_X11
#include "x11window.h"

#include <netwm.h>
#include <xcb/xcb_icccm.h>
#endif

#include <drm_mode.h>
#include <ranges>

#include <linux/input.h>

using namespace std::chrono_literals;

namespace KWin
{

enum class DeviceType {
    Desktop,
    Laptop,
    Phone,
    Handheld,
};

class LidSwitch : public InputDevice
{
    Q_OBJECT

public:
    explicit LidSwitch(QObject *parent = nullptr)
        : InputDevice(parent)
    {
    }

    QString name() const override
    {
        return QStringLiteral("lid switch");
    }

    bool isEnabled() const override
    {
        return true;
    }
    void setEnabled(bool enabled) override
    {
    }

    bool isKeyboard() const override
    {
        return false;
    }
    bool isPointer() const override
    {
        return false;
    }
    bool isTouchpad() const override
    {
        return false;
    }
    bool isTouch() const override
    {
        return false;
    }
    bool isTabletTool() const override
    {
        return false;
    }
    bool isTabletPad() const override
    {
        return false;
    }
    bool isTabletModeSwitch() const override
    {
        return false;
    }
    bool isLidSwitch() const override
    {
        return true;
    }
};

class OutputChangesTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void init();
    void cleanup();

    void testWindowSticksToOutputAfterOutputIsDisabled();
    void testOffscreenFramesFollowWindowToEnabledOutput();
    void testOffscreenFramesPauseOnBackendDisable();
    void testWindowSticksToOutputAfterAnotherOutputIsDisabled();
    void testWindowSticksToOutputAfterOutputIsMoved_data();
    void testWindowSticksToOutputAfterOutputIsMoved();
    void testWindowSticksToOutputAfterOutputsAreSwappedLeftToRight();
    void testWindowSticksToOutputAfterOutputsAreSwappedRightToLeft();

    void testWindowRestoredAfterEnablingOutput();
    void testMaximizedWindowRestoredAfterEnablingOutput();
    void testFullScreenWindowRestoredAfterEnablingOutput();
    void testQuickTiledWindowRestoredAfterEnablingOutput();
    void testTransientOwnedWindowRestoredAfterEnablingOutput_data();
    void testTransientOwnedWindowRestoredAfterEnablingOutput();
    void testStackPlacementOutputHistory_data();
    void testStackPlacementOutputHistory();
    void testQuickTileUntileWindowRestoredAfterEnablingOutput();
    void testCustomTiledWindowRestoredAfterEnablingOutput_data();
    void testCustomTiledWindowRestoredAfterEnablingOutput();
    void testWindowRestoredAfterChangingScale();
    void testLargeWindowRestoredAfterChangingScale();
    void testMaximizeStateRestoredAfterEnablingOutput_data();
    void testMaximizeStateRestoredAfterEnablingOutput();
    void testInvalidGeometryRestoreAfterEnablingOutput();
    void testMaximizedWindowDoesntDisappear_data();
    void testMaximizedWindowDoesntDisappear();
    void testXwaylandScaleChange();

    void testWindowNotRestoredAfterMovingWindowAndEnablingOutput();
    void testLaptopLidClosed();
    void testGenerateConfigs_data();
    void testGenerateConfigs();
    void testGeneratePartialConfigs();
    void testAutorotate_data();
    void testAutorotate();
    void testSettingRestoration_data();
    void testSettingRestoration();
    void testSettingRestoration_initialParsingFailure();
    void testSettingRestoration_replacedMode();
    void testCursorRestoration();

    void testEvacuateTiledWindowFromRemovedOutput_data();
    void testEvacuateTiledWindowFromRemovedOutput();

    void testMirroring_data();
    void testMirroring();

    void testAutoBrightness();
    void testPerOutputDesktopsOutputToggle();
    void testTemporaryDpmsHotplug();
    void testDpmsWakeDuringSleep();
    void testTemporaryDpmsHotplugEnableChange();
    void testDeletedWindowOutputUpdatedOnOutputRemoval();
    void testSendToOutputRebasesReleasedTransientFloating();
    void testActiveOutputUpdatedBeforeOutputRemovedAndReentrantRearrange();
    void testOutputConfigurationStoreEmptyModes();
};

void OutputChangesTest::initTestCase()
{
    qRegisterMetaType<Window *>();

    QVERIFY(waylandServer()->init(qAppName()));

    kwinApp()->start();
    Test::setOutputConfig({
        Rect(0, 0, 1280, 1024),
        Rect(1280, 0, 1280, 1024),
    });

    const auto outputs = workspace()->outputs();
    QCOMPARE(outputs.count(), 2);
    QCOMPARE(outputs[0]->geometry(), Rect(0, 0, 1280, 1024));
    QCOMPARE(outputs[1]->geometry(), Rect(1280, 0, 1280, 1024));
}

void OutputChangesTest::init()
{
    // delete the previous output config, to avoid previous runs messing with this one
    workspace()->outputConfigureStore()->clear();

    Test::setOutputConfig({
        Rect(0, 0, 1280, 1024),
        Rect(1280, 0, 1280, 1024),
    });
    QVERIFY(Test::setupWaylandConnection());

    workspace()->setActiveOutput(QPoint(640, 512));
    input()->pointer()->warp(QPoint(640, 512));
}

void OutputChangesTest::cleanup()
{
    Test::destroyWaylandConnection();
    VirtualDesktopManager::self()->setPerOutputVirtualDesktops(false);
    VirtualDesktopManager::self()->setCount(1);
}

void OutputChangesTest::testWindowSticksToOutputAfterOutputIsDisabled()
{
    auto outputs = kwinApp()->outputBackend()->outputs();

    // Create a window.
    std::unique_ptr<KWayland::Client::Surface> surface(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface(Test::createXdgToplevelSurface(surface.get()));
    auto window = Test::renderAndWaitForShown(surface.get(), QSize(100, 50), Qt::blue);
    QVERIFY(window);

    // Move the window to some predefined position so the test is more robust.
    window->move(QPoint(1280 + 42, 0 + 67));
    QCOMPARE(window->frameGeometry(), RectF(1280 + 42, 0 + 67, 100, 50));

    // Disable the output where the window is on.
    OutputConfiguration config;
    {
        auto changeSet = config.changeSet(outputs[1]);
        changeSet->enabled = false;
    }
    QVERIFY(workspace()->applyOutputConfiguration(config));

    // The window will be sent to the second output, which is at (0, 0).
    QCOMPARE(window->frameGeometry(), RectF(0 + 42, 0 + 67, 100, 50));
}

void OutputChangesTest::testOffscreenFramesFollowWindowToEnabledOutput()
{
    const auto outputs = kwinApp()->outputBackend()->outputs();
    const auto surface = Test::createSurface();
    const auto shellSurface = Test::createXdgToplevelSurface(surface.get());
    auto *window = Test::renderAndWaitForShown(surface.get(), QSize(100, 50), Qt::blue);
    QVERIFY(window);
    window->move(QPoint(1280 + 42, 67));
    QCOMPARE(window->output(), workspace()->findOutput(outputs[1]));
    window->setMinimized(true);
    QTRY_VERIFY(!window->windowItem()->isVisible());
    window->refOffscreenRendering();
    const auto stopRendering = qScopeGuard([window] {
        window->unrefOffscreenRendering();
    });

    QSignalSpy frameCallback(surface.get(), &KWayland::Client::Surface::frameRendered);
    surface->setupFrameCallback();
    surface->commit(KWayland::Client::Surface::CommitFlag::None);
    QTRY_COMPARE(frameCallback.count(), 1);

    OutputConfiguration config;
    config.changeSet(outputs[1])->enabled = false;
    QVERIFY(workspace()->applyOutputConfiguration(config));
    QCOMPARE(window->output(), workspace()->findOutput(outputs[0]));
    QVERIFY(!window->windowItem()->isVisible());

    surface->setupFrameCallback();
    surface->commit(KWayland::Client::Surface::CommitFlag::None);
    QTRY_COMPARE(frameCallback.count(), 2);
}

void OutputChangesTest::testOffscreenFramesPauseOnBackendDisable()
{
    const auto surface = Test::createSurface();
    const auto shellSurface = Test::createXdgToplevelSurface(surface.get());
    auto *window = Test::renderAndWaitForShown(surface.get(), QSize(100, 50), Qt::blue);
    QVERIFY(window);
    window->setMinimized(true);
    QTRY_VERIFY(!window->windowItem()->isVisible());
    auto *logicalOutput = window->output();
    QVERIFY(logicalOutput);
    auto *backend = logicalOutput->backendOutput();
    QVERIFY(backend->isEnabled());
    QVERIFY(backend->refreshRate() > 0);

    window->refOffscreenRendering();
    const auto stopRendering = qScopeGuard([window] {
        window->unrefOffscreenRendering();
    });
    QSignalSpy frameCallback(surface.get(), &KWayland::Client::Surface::frameRendered);
    surface->setupFrameCallback();
    surface->commit(KWayland::Client::Surface::CommitFlag::None);
    QTRY_COMPARE(frameCallback.count(), 1);

    // Keep the same live output and mode, but toggle its backend eligibility
    // without asking the workspace to rearrange windows.
    QSignalSpy outputsChanged(workspace(), &Workspace::outputsChanged);
    OutputConfiguration enable;
    enable.changeSet(backend)->enabled = true;
    const auto restoreOutput = qScopeGuard([backend, &enable] {
        if (!backend->isEnabled()) {
            backend->applyChanges(enable);
        }
    });
    OutputConfiguration disable;
    disable.changeSet(backend)->enabled = false;
    backend->applyChanges(disable);
    QVERIFY(!backend->isEnabled());
    QCOMPARE(window->output(), logicalOutput);
    QCOMPARE(outputsChanged.count(), 0);

    surface->setupFrameCallback();
    surface->commit(KWayland::Client::Surface::CommitFlag::None);
    QVERIFY(Test::waylandSync());
    QVERIFY(!frameCallback.wait(100ms));
    QCOMPARE(frameCallback.count(), 1);

    backend->applyChanges(enable);
    QTRY_COMPARE(frameCallback.count(), 2);
    QCOMPARE(window->output(), logicalOutput);
    QCOMPARE(outputsChanged.count(), 0);
}

void OutputChangesTest::testWindowSticksToOutputAfterAnotherOutputIsDisabled()
{
    auto outputs = kwinApp()->outputBackend()->outputs();

    // Create a window.
    std::unique_ptr<KWayland::Client::Surface> surface(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface(Test::createXdgToplevelSurface(surface.get()));
    auto window = Test::renderAndWaitForShown(surface.get(), QSize(100, 50), Qt::blue);
    QVERIFY(window);

    // Move the window to the second output.
    window->move(QPoint(1280 + 42, 67));
    QCOMPARE(window->frameGeometry(), RectF(1280 + 42, 67, 100, 50));

    // Disable the first output.
    OutputConfiguration config;
    {
        auto changeSet = config.changeSet(outputs[0]);
        changeSet->enabled = false;
    }
    {
        auto changeSet = config.changeSet(outputs[1]);
        changeSet->pos = QPoint(0, 0);
        changeSet->enabled = true;
    }
    QVERIFY(workspace()->applyOutputConfiguration(config));

    QCOMPARE(workspace()->outputs().front()->geometry(), Rect(0, 0, 1280, 1024));

    // The position of the window relative to its output should remain the same.
    QCOMPARE(window->frameGeometry(), RectF(42, 67, 100, 50));
}

void OutputChangesTest::testWindowSticksToOutputAfterOutputIsMoved_data()
{
    QTest::addColumn<QuickTileFlag>("tileMode");

    QTest::addRow("Not tiled") << QuickTileFlag::None;
    QTest::addRow("Quick Left") << QuickTileFlag::Left;
    QTest::addRow("Quick Right") << QuickTileFlag::Right;
    QTest::addRow("Quick Top") << QuickTileFlag::Top;
    QTest::addRow("Quick Bottom") << QuickTileFlag::Bottom;
    QTest::addRow("Custom") << QuickTileFlag::Custom;
}

void OutputChangesTest::testWindowSticksToOutputAfterOutputIsMoved()
{
    auto outputs = kwinApp()->outputBackend()->outputs();

    Test::XdgToplevelWindow window;
    QVERIFY(window.show(QSize(100, 50)));
    QFETCH(QuickTileFlag, tileMode);

    {
        OutputConfiguration config;
        config.changeSet(outputs[0])->pos = QPoint(1280 + 20, 1024 + 20);
        config.changeSet(outputs[1])->pos = QPoint(0, 0);
        QVERIFY(workspace()->applyOutputConfiguration(config));
    }

    // Move the window to some predefined position so the test is more robust.
    window.m_window->move(QPoint(1280 + 42, 1024 + 67));
    if (tileMode != QuickTileFlag::None) {
        // this ensures any configure events up to this point were received
        QVERIFY(Test::waylandSync());
        // now tile it
        window.m_window->setQuickTileModeAtCurrentPosition(tileMode);
        QVERIFY(window.handleConfigure());
    } else {
        QCOMPARE(window.m_window->frameGeometry(), RectF(1280 + 42, 1024 + 67, 100, 50));
    }
    const RectF oldGeometry = window.m_window->frameGeometry();

    // move the first output
    {
        OutputConfiguration config;
        config.changeSet(outputs[0])->pos = QPoint(1280 + 0, 1024 + 40);
        QVERIFY(workspace()->applyOutputConfiguration(config));
    }

    // The position of the window relative to its output should remain the same.
    QCOMPARE(window.m_window->frameGeometry(), oldGeometry.translated(-20, 20));
}

void OutputChangesTest::testWindowSticksToOutputAfterOutputsAreSwappedLeftToRight()
{
    // This test verifies that a window placed on the left monitor sticks
    // to that monitor even after the monitors are swapped horizontally.

    const auto outputs = kwinApp()->outputBackend()->outputs();

    // Create a window.
    std::unique_ptr<KWayland::Client::Surface> surface(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface(Test::createXdgToplevelSurface(surface.get()));
    auto window = Test::renderAndWaitForShown(surface.get(), QSize(100, 50), Qt::blue);
    QVERIFY(window);

    // Move the window to the left output.
    window->move(QPointF(0, 0));
    QCOMPARE(window->output()->backendOutput(), outputs[0]);
    QCOMPARE(window->frameGeometry(), RectF(0, 0, 100, 50));

    // Swap outputs.
    OutputConfiguration config;
    {
        auto changeSet1 = config.changeSet(outputs[0]);
        changeSet1->pos = QPoint(1280, 0);
        auto changeSet2 = config.changeSet(outputs[1]);
        changeSet2->pos = QPoint(0, 0);
    }
    QVERIFY(workspace()->applyOutputConfiguration(config));

    // The window should be still on its original output.
    QCOMPARE(window->output()->backendOutput(), outputs[0]);
    QCOMPARE(window->frameGeometry(), RectF(1280, 0, 100, 50));
}

void OutputChangesTest::testWindowSticksToOutputAfterOutputsAreSwappedRightToLeft()
{
    // This test verifies that a window placed on the right monitor sticks
    // to that monitor even after the monitors are swapped horizontally.

    const auto outputs = kwinApp()->outputBackend()->outputs();

    // Create a window.
    std::unique_ptr<KWayland::Client::Surface> surface(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface(Test::createXdgToplevelSurface(surface.get()));
    auto window = Test::renderAndWaitForShown(surface.get(), QSize(100, 50), Qt::blue);
    QVERIFY(window);

    // Move the window to the right output.
    window->move(QPointF(1280, 0));
    QCOMPARE(window->output()->backendOutput(), outputs[1]);
    QCOMPARE(window->frameGeometry(), RectF(1280, 0, 100, 50));

    // Swap outputs.
    OutputConfiguration config;
    {
        auto changeSet1 = config.changeSet(outputs[0]);
        changeSet1->pos = QPoint(1280, 0);
        auto changeSet2 = config.changeSet(outputs[1]);
        changeSet2->pos = QPoint(0, 0);
    }
    QVERIFY(workspace()->applyOutputConfiguration(config));

    // The window should be still on its original output.
    QCOMPARE(window->output()->backendOutput(), outputs[1]);
    QCOMPARE(window->frameGeometry(), RectF(0, 0, 100, 50));
}

void OutputChangesTest::testWindowRestoredAfterEnablingOutput()
{
    // This test verifies that a window will be moved back to its original output when it's hotplugged.

    const auto outputs = kwinApp()->outputBackend()->outputs();

    // Create a window.
    std::unique_ptr<KWayland::Client::Surface> surface(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface(Test::createXdgToplevelSurface(surface.get()));
    auto window = Test::renderAndWaitForShown(surface.get(), QSize(100, 50), Qt::blue);
    QVERIFY(window);

    // Move the window to the right output.
    window->move(QPointF(1280 + 50, 100));
    QCOMPARE(window->output()->backendOutput(), outputs[1]);
    QCOMPARE(window->frameGeometry(), RectF(1280 + 50, 100, 100, 50));

    // Disable the right output.
    OutputConfiguration config1;
    {
        auto changeSet = config1.changeSet(outputs[1]);
        changeSet->enabled = false;
    }
    QVERIFY(workspace()->applyOutputConfiguration(config1));

    // The window will be moved to the left monitor.
    QCOMPARE(window->output()->backendOutput(), outputs[0]);
    QCOMPARE(window->frameGeometry(), RectF(50, 100, 100, 50));

    // Enable the right monitor.
    OutputConfiguration config2;
    {
        auto changeSet = config2.changeSet(outputs[1]);
        changeSet->enabled = true;
    }
    QVERIFY(workspace()->applyOutputConfiguration(config2));

    // The window will be moved back to the right monitor.
    QCOMPARE(window->output()->backendOutput(), outputs[1]);
    QCOMPARE(window->frameGeometry(), RectF(1280 + 50, 100, 100, 50));
}

void OutputChangesTest::testWindowNotRestoredAfterMovingWindowAndEnablingOutput()
{
    // This test verifies that a window won't be moved to its original output when it's
    // hotplugged because the window was moved manually by the user.

    const auto outputs = kwinApp()->outputBackend()->outputs();

    // Create a window.
    std::unique_ptr<KWayland::Client::Surface> surface(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface(Test::createXdgToplevelSurface(surface.get()));
    auto window = Test::renderAndWaitForShown(surface.get(), QSize(100, 50), Qt::blue);
    QVERIFY(window);

    // Move the window to the right output.
    window->move(QPointF(1280 + 50, 100));
    QCOMPARE(window->output()->backendOutput(), outputs[1]);
    QCOMPARE(window->frameGeometry(), RectF(1280 + 50, 100, 100, 50));

    // Disable the right output.
    OutputConfiguration config1;
    {
        auto changeSet = config1.changeSet(outputs[1]);
        changeSet->enabled = false;
    }
    QVERIFY(workspace()->applyOutputConfiguration(config1));

    // The window will be moved to the left monitor.
    QCOMPARE(window->output()->backendOutput(), outputs[0]);
    QCOMPARE(window->frameGeometry(), RectF(50, 100, 100, 50));

    // Pretend that the user moved the window.
    workspace()->slotWindowMove();
    QVERIFY(window->isInteractiveMove());
    window->keyPressEvent(Qt::Key_Right);
    window->keyPressEvent(Qt::Key_Enter);
    QCOMPARE(window->frameGeometry(), RectF(58, 100, 100, 50));

    // Enable the right monitor.
    OutputConfiguration config2;
    {
        auto changeSet = config2.changeSet(outputs[1]);
        changeSet->enabled = true;
    }
    QVERIFY(workspace()->applyOutputConfiguration(config2));

    // The window is still on the left monitor because user manually moved it.
    QCOMPARE(window->output()->backendOutput(), outputs[0]);
    QCOMPARE(window->frameGeometry(), RectF(58, 100, 100, 50));
}

void OutputChangesTest::testMaximizedWindowRestoredAfterEnablingOutput()
{
    // This test verifies that a maximized window will be moved to its original
    // output when it's re-enabled.

    const auto outputs = kwinApp()->outputBackend()->outputs();

    // Create a window.
    std::unique_ptr<KWayland::Client::Surface> surface(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface(Test::createXdgToplevelSurface(surface.get()));
    auto window = Test::renderAndWaitForShown(surface.get(), QSize(100, 50), Qt::blue);
    QVERIFY(window);

    // kwin will send a configure event with the activated state.
    QSignalSpy toplevelConfigureRequestedSpy(shellSurface.get(), &Test::XdgToplevel::configureRequested);
    QSignalSpy surfaceConfigureRequestedSpy(shellSurface->xdgSurface(), &Test::XdgSurface::configureRequested);
    QVERIFY(surfaceConfigureRequestedSpy.wait());

    // Move the window to the right monitor and make it maximized.
    QSignalSpy frameGeometryChangedSpy(window, &Window::frameGeometryChanged);
    window->move(QPointF(1280 + 50, 100));
    window->maximize(MaximizeFull);
    QVERIFY(surfaceConfigureRequestedSpy.wait());
    QCOMPARE(toplevelConfigureRequestedSpy.last().at(0).value<QSize>(), QSize(1280, 1024));
    shellSurface->xdgSurface()->ack_configure(surfaceConfigureRequestedSpy.last().at(0).value<quint32>());
    Test::render(surface.get(), QSize(1280, 1024), Qt::blue);
    QVERIFY(frameGeometryChangedSpy.wait());
    QCOMPARE(window->frameGeometry(), RectF(1280, 0, 1280, 1024));
    QCOMPARE(window->moveResizeGeometry(), RectF(1280, 0, 1280, 1024));
    QCOMPARE(window->output()->backendOutput(), outputs[1]);
    QCOMPARE(window->maximizeMode(), MaximizeFull);
    QCOMPARE(window->requestedMaximizeMode(), MaximizeFull);
    QCOMPARE(window->geometryRestore(), RectF(1280 + 50, 100, 100, 50));

    // Disable the right output.
    OutputConfiguration config1;
    {
        auto changeSet = config1.changeSet(outputs[1]);
        changeSet->enabled = false;
    }
    QVERIFY(workspace()->applyOutputConfiguration(config1));

    // The window will be moved to the left monitor, the geometry restore will be updated too.
    QCOMPARE(window->frameGeometry(), RectF(0, 0, 1280, 1024));
    QCOMPARE(window->moveResizeGeometry(), RectF(0, 0, 1280, 1024));
    QCOMPARE(window->output()->backendOutput(), outputs[0]);
    QCOMPARE(window->maximizeMode(), MaximizeFull);
    QCOMPARE(window->requestedMaximizeMode(), MaximizeFull);
    QCOMPARE(window->geometryRestore(), RectF(50, 100, 100, 50));

    // Enable the right monitor.
    OutputConfiguration config2;
    {
        auto changeSet = config2.changeSet(outputs[1]);
        changeSet->enabled = true;
    }
    QVERIFY(workspace()->applyOutputConfiguration(config2));

    // The window will be moved back to the right monitor, the geometry restore will be updated too.
    QCOMPARE(window->frameGeometry(), RectF(1280, 0, 1280, 1024));
    QCOMPARE(window->moveResizeGeometry(), RectF(1280, 0, 1280, 1024));
    QCOMPARE(window->output()->backendOutput(), outputs[1]);
    QCOMPARE(window->maximizeMode(), MaximizeFull);
    QCOMPARE(window->requestedMaximizeMode(), MaximizeFull);
    QCOMPARE(window->geometryRestore(), RectF(1280 + 50, 100, 100, 50));
}

void OutputChangesTest::testFullScreenWindowRestoredAfterEnablingOutput()
{
    // This test verifies that a fullscreen window will be moved to its original
    // output when it's re-enabled.

    const auto outputs = kwinApp()->outputBackend()->outputs();

    // Create a window.
    std::unique_ptr<KWayland::Client::Surface> surface(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface(Test::createXdgToplevelSurface(surface.get()));
    auto window = Test::renderAndWaitForShown(surface.get(), QSize(100, 50), Qt::blue);
    QVERIFY(window);

    // kwin will send a configure event with the activated state.
    QSignalSpy toplevelConfigureRequestedSpy(shellSurface.get(), &Test::XdgToplevel::configureRequested);
    QSignalSpy surfaceConfigureRequestedSpy(shellSurface->xdgSurface(), &Test::XdgSurface::configureRequested);
    QVERIFY(surfaceConfigureRequestedSpy.wait());

    // Move the window to the right monitor and make it fullscreen.
    QSignalSpy frameGeometryChangedSpy(window, &Window::frameGeometryChanged);
    window->move(QPointF(1280 + 50, 100));
    window->setFullScreen(true);
    QVERIFY(surfaceConfigureRequestedSpy.wait());
    QCOMPARE(toplevelConfigureRequestedSpy.last().at(0).value<QSize>(), QSize(1280, 1024));
    shellSurface->xdgSurface()->ack_configure(surfaceConfigureRequestedSpy.last().at(0).value<quint32>());
    Test::render(surface.get(), QSize(1280, 1024), Qt::blue);
    QVERIFY(frameGeometryChangedSpy.wait());
    QCOMPARE(window->frameGeometry(), RectF(1280, 0, 1280, 1024));
    QCOMPARE(window->moveResizeGeometry(), RectF(1280, 0, 1280, 1024));
    QCOMPARE(window->output()->backendOutput(), outputs[1]);
    QCOMPARE(window->isFullScreen(), true);
    QCOMPARE(window->isRequestedFullScreen(), true);
    QCOMPARE(window->fullscreenGeometryRestore(), RectF(1280 + 50, 100, 100, 50));

    // Disable the right output.
    OutputConfiguration config1;
    {
        auto changeSet = config1.changeSet(outputs[1]);
        changeSet->enabled = false;
    }
    QVERIFY(workspace()->applyOutputConfiguration(config1));

    // The window will be moved to the left monitor, the geometry restore will be updated too.
    QCOMPARE(window->frameGeometry(), RectF(0, 0, 1280, 1024));
    QCOMPARE(window->moveResizeGeometry(), RectF(0, 0, 1280, 1024));
    QCOMPARE(window->output()->backendOutput(), outputs[0]);
    QCOMPARE(window->isFullScreen(), true);
    QCOMPARE(window->isRequestedFullScreen(), true);
    QCOMPARE(window->fullscreenGeometryRestore(), RectF(50, 100, 100, 50));

    // Enable the right monitor.
    OutputConfiguration config2;
    {
        auto changeSet = config2.changeSet(outputs[1]);
        changeSet->enabled = true;
    }
    QVERIFY(workspace()->applyOutputConfiguration(config2));

    // The window will be moved back to the right monitor, the geometry restore will be updated too.
    QCOMPARE(window->frameGeometry(), RectF(1280, 0, 1280, 1024));
    QCOMPARE(window->moveResizeGeometry(), RectF(1280, 0, 1280, 1024));
    QCOMPARE(window->output()->backendOutput(), outputs[1]);
    QCOMPARE(window->isFullScreen(), true);
    QCOMPARE(window->isRequestedFullScreen(), true);
    QCOMPARE(window->fullscreenGeometryRestore(), RectF(1280 + 50, 100, 100, 50));
}

void OutputChangesTest::testQuickTiledWindowRestoredAfterEnablingOutput()
{
    // This test verifies that a quick tiled window will be moved to
    // its original output and tile when the output is re-enabled

    const auto outputs = kwinApp()->outputBackend()->outputs();

    // Create a window.
    std::unique_ptr<KWayland::Client::Surface> surface(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface(Test::createXdgToplevelSurface(surface.get()));
    auto window = Test::renderAndWaitForShown(surface.get(), QSize(100, 50), Qt::blue);
    QVERIFY(window);

    // kwin will send a configure event with the activated state.
    QSignalSpy toplevelConfigureRequestedSpy(shellSurface.get(), &Test::XdgToplevel::configureRequested);
    QSignalSpy surfaceConfigureRequestedSpy(shellSurface->xdgSurface(), &Test::XdgSurface::configureRequested);
    QSignalSpy tileChangedSpy(window, &Window::tileChanged);
    QVERIFY(surfaceConfigureRequestedSpy.wait());

    // Move the window to the right monitor and tile it to the right.
    QSignalSpy frameGeometryChangedSpy(window, &Window::frameGeometryChanged);
    window->move(QPointF(1280 + 50, 100));
    window->setQuickTileModeAtCurrentPosition(QuickTileFlag::Right);
    QVERIFY(surfaceConfigureRequestedSpy.wait());
    QCOMPARE(toplevelConfigureRequestedSpy.last().at(0).value<QSize>(), QSize(1280 / 2, 1024));
    shellSurface->xdgSurface()->ack_configure(surfaceConfigureRequestedSpy.last().at(0).value<quint32>());
    Test::render(surface.get(), QSize(1280 / 2, 1024), Qt::blue);
    QVERIFY(frameGeometryChangedSpy.wait());
    const RectF rightQuickTileGeomScreen2 = RectF(1280 + 1280 / 2, 0, 1280 / 2, 1024);
    const RectF rightQuickTileGeomScreen1 = RectF(1280 / 2, 0, 1280 / 2, 1024);
    QCOMPARE(window->frameGeometry(), rightQuickTileGeomScreen2);
    QCOMPARE(window->moveResizeGeometry(), rightQuickTileGeomScreen2);
    QCOMPARE(window->output()->backendOutput(), outputs[1]);
    QCOMPARE(window->quickTileMode(), QuickTileFlag::Right);
    QCOMPARE(window->requestedQuickTileMode(), QuickTileFlag::Right);
    QCOMPARE(window->geometryRestore(), RectF(1280 + 50, 100, 100, 50));

    // Disable the right output.
    OutputConfiguration config1;
    {
        auto changeSet = config1.changeSet(outputs[1]);
        changeSet->enabled = false;
    }

    QVERIFY(workspace()->applyOutputConfiguration(config1));

    QVERIFY(surfaceConfigureRequestedSpy.wait());
    QCOMPARE(toplevelConfigureRequestedSpy.last().at(0).value<QSize>(), QSize(1280 / 2, 1024));
    shellSurface->xdgSurface()->ack_configure(surfaceConfigureRequestedSpy.last().at(0).value<quint32>());
    Test::render(surface.get(), QSize(1280 / 2, 1024), Qt::blue);

    // The window will be moved to the left monitor
    QCOMPARE(window->output()->backendOutput(), outputs[0]);
    QVERIFY(tileChangedSpy.wait());
    QCOMPARE(window->frameGeometry(), rightQuickTileGeomScreen1);
    QCOMPARE(window->moveResizeGeometry(), rightQuickTileGeomScreen1);

    // Enable the right monitor again
    OutputConfiguration config2;
    {
        auto changeSet = config2.changeSet(outputs[1]);
        changeSet->enabled = true;
    }
    QVERIFY(workspace()->applyOutputConfiguration(config2));
    QVERIFY(surfaceConfigureRequestedSpy.wait());
    shellSurface->xdgSurface()->ack_configure(surfaceConfigureRequestedSpy.last().at(0).value<quint32>());
    Test::render(surface.get(), QSize(1280 / 2, 1024), Qt::blue);
    QVERIFY(tileChangedSpy.wait());

    // The window will be moved back to the right monitor, and put in the correct tile
    QCOMPARE(window->frameGeometry(), rightQuickTileGeomScreen2);
    QCOMPARE(window->moveResizeGeometry(), rightQuickTileGeomScreen2);
    QCOMPARE(window->output()->backendOutput(), outputs[1]);
    QCOMPARE(window->quickTileMode(), QuickTileFlag::Right);
    QCOMPARE(window->requestedQuickTileMode(), QuickTileFlag::Right);
    QCOMPARE(window->geometryRestore(), RectF(1280 + 50, 100, 100, 50));
}

void OutputChangesTest::testTransientOwnedWindowRestoredAfterEnablingOutput_data()
{
    QTest::addColumn<bool>("restorationPending");
    QTest::newRow("settled-owned") << false;
    QTest::newRow("restoration-pending") << true;
}

void OutputChangesTest::testTransientOwnedWindowRestoredAfterEnablingOutput()
{
    // NT06A: a transient-owned window's automatic tile geometry is not the user's placement.
    // An output-layout away-and-back must replay the floating frame A - the geometry the
    // window had before the ownership - never the automatic tile rectangle, whether the client
    // is settled in the tile or a restoration is in flight.
    QFETCH(bool, restorationPending);
    const auto outputs = kwinApp()->outputBackend()->outputs();

    std::unique_ptr<KWayland::Client::Surface> surface(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface(Test::createXdgToplevelSurface(surface.get()));
    shellSurface->set_app_id(QStringLiteral("org.example.owned-away-back"));
    auto window = Test::renderAndWaitForShown(surface.get(), QSize(100, 50), Qt::blue);
    QVERIFY(window);
    QSignalSpy toplevelConfigureRequestedSpy(shellSurface.get(), &Test::XdgToplevel::configureRequested);
    QSignalSpy surfaceConfigureRequestedSpy(shellSurface->xdgSurface(), &Test::XdgSurface::configureRequested);
    QVERIFY(surfaceConfigureRequestedSpy.wait());

    // The floating frame A on the right output (moved before any configure is acknowledged,
    // as the stock away-and-back rows do).
    window->move(QPointF(1280 + 50, 100));
    QCOMPARE(window->output()->backendOutput(), outputs[1]);
    const RectF floatingA = RectF(1280 + 50, 100, 100, 50);
    QCOMPARE(window->frameGeometry(), floatingA);
    shellSurface->xdgSurface()->ack_configure(surfaceConfigureRequestedSpy.last().at(0).value<quint32>());
    Test::render(surface.get(), QSize(100, 50), Qt::blue);
    QVERIFY(Test::waylandSync());

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    KWin::TransientPlacementWriter writer(directory.filePath(QStringLiteral("placementrc")));
    QObject provider;
    const auto token = writer.registerProvider(&provider);
    const auto id = window->internalId();
    const auto key = QStringLiteral("org.example.owned-away-back");
    QVERIFY(writer.trackWindow(id, key));
    QCOMPARE(writer.record(token, 1, {id, QRectF(floatingA), 1, KWin::TransientPlacementWriter::Origin::Manual}), KWin::TransientPlacementWriter::Result::Accepted);
    KWin::TransientTileController controller;
    auto manager = workspace()->tileManager(window->moveResizeOutput());
    auto desktop = VirtualDesktopManager::self()->currentDesktop(window->moveResizeOutput());
    QCOMPARE(controller.createTree(manager, desktop, RectF(0.5, 0, 0.5, 1)), KWin::TransientTileController::Result::Accepted);
    const auto managed = controller.tile()->windowGeometry();
    QVERIFY(managed.width() > 0 && managed.height() > 0);
    auto state = writer.snapshot();
    surfaceConfigureRequestedSpy.clear();
    QCOMPARE(controller.admit(controller.generation(), window, &writer, token, key, state.providerRevision, state.mapRevision), KWin::TransientTileController::Result::Accepted);
    QVERIFY(surfaceConfigureRequestedSpy.wait());
    shellSurface->xdgSurface()->ack_configure(surfaceConfigureRequestedSpy.last().at(0).value<quint32>());
    Test::render(surface.get(), managed.size().toSize(), Qt::cyan);
    QVERIFY(Test::waylandSync());
    QCOMPARE(window->frameGeometry(), managed);
    QVERIFY(window->ownedTransientPlacementGeneration() != 0u);
    surfaceConfigureRequestedSpy.clear();

    if (restorationPending) {
        // The explicit restore is dispatched and its configure is still unacknowledged.
        workspace()->performWindowOperation(window, Options::UntileOrRestoreOp);
        QCOMPARE(QRectF(window->moveResizeGeometry()), QRectF(floatingA));
        QVERIFY(surfaceConfigureRequestedSpy.wait());
        surfaceConfigureRequestedSpy.clear();
    }

    // Disable the right output: the ownership releases and the window migrates left.
    OutputConfiguration config1;
    {
        auto changeSet = config1.changeSet(outputs[1]);
        changeSet->enabled = false;
    }
    QVERIFY(workspace()->applyOutputConfiguration(config1));
    if (!surfaceConfigureRequestedSpy.isEmpty() || surfaceConfigureRequestedSpy.wait()) {
        shellSurface->xdgSurface()->ack_configure(surfaceConfigureRequestedSpy.last().at(0).value<quint32>());
        Test::render(surface.get(), window->moveResizeGeometry().size().toSize(), Qt::blue);
        QVERIFY(Test::waylandSync());
    }
    QCOMPARE(window->output()->backendOutput(), outputs[0]);
    // The public routing query: zero once the ownership no longer holds the placement.
    QCOMPARE(window->ownedTransientPlacementGeneration(), 0u);

    // Enable the right output again: the replay returns the floating frame A, never the tile.
    OutputConfiguration config2;
    {
        auto changeSet = config2.changeSet(outputs[1]);
        changeSet->enabled = true;
    }
    QVERIFY(workspace()->applyOutputConfiguration(config2));
    // The replay's geometry may queue behind the migration's coalesced configures; the frame
    // follows once the client has acknowledged everything pending.
    for (int i = 0; i < 4 && window->frameGeometry() != floatingA; ++i) {
        if (!surfaceConfigureRequestedSpy.isEmpty() || surfaceConfigureRequestedSpy.wait(1000)) {
            shellSurface->xdgSurface()->ack_configure(surfaceConfigureRequestedSpy.last().at(0).value<quint32>());
            Test::render(surface.get(), floatingA.size().toSize(), Qt::green);
            QVERIFY(Test::waylandSync());
        } else {
            break;
        }
    }
    // A position-only replay publishes without a configure; the output follows the frame on
    // the event loop.
    QTRY_COMPARE(window->output()->backendOutput(), outputs[1]);
    QCOMPARE(window->frameGeometry(), floatingA);
    QCOMPARE(window->quickTileMode(), QuickTileFlag::None);
    QCOMPARE(window->requestedQuickTileMode(), QuickTileMode(QuickTileFlag::None));
    QCOMPARE(window->geometryRestore(), floatingA);
}

enum class StackHistoryScenario {
    Automatic,
    Ordinary,
    LateCommit,
    NewerOrdinary,
    MoveBeforeCommit,
    ResizeBeforeCommit,
    SpontaneousResize,
    Rearrange,
    UntileInFlight,
    ReleaseInCallback,
    PlacementInCallback,
};

void OutputChangesTest::testStackPlacementOutputHistory_data()
{
    QTest::addColumn<StackHistoryScenario>("scenario");
    QTest::newRow("script-stack-cell") << StackHistoryScenario::Automatic;
    QTest::newRow("ordinary-geometry") << StackHistoryScenario::Ordinary;
    QTest::newRow("stack-cell-committed-after-output-loss") << StackHistoryScenario::LateCommit;
    QTest::newRow("newer-ordinary-move") << StackHistoryScenario::NewerOrdinary;
    QTest::newRow("move-before-stack-commit") << StackHistoryScenario::MoveBeforeCommit;
    QTest::newRow("resize-before-stack-commit") << StackHistoryScenario::ResizeBeforeCommit;
    QTest::newRow("spontaneous-resize-after-move") << StackHistoryScenario::SpontaneousResize;
    QTest::newRow("rearrange-keeps-stack-origin") << StackHistoryScenario::Rearrange;
    QTest::newRow("untile-in-flight") << StackHistoryScenario::UntileInFlight;
    QTest::newRow("release-in-placement-callback") << StackHistoryScenario::ReleaseInCallback;
    QTest::newRow("newer-placement-in-callback") << StackHistoryScenario::PlacementInCallback;
}

void OutputChangesTest::testStackPlacementOutputHistory()
{
    QFETCH(StackHistoryScenario, scenario);
    const bool lateCommit = scenario == StackHistoryScenario::LateCommit;
    const bool moveBeforeCommit = scenario == StackHistoryScenario::MoveBeforeCommit;
    const bool resizeBeforeCommit = scenario == StackHistoryScenario::ResizeBeforeCommit;
    const auto outputs = kwinApp()->outputBackend()->outputs();
    QCOMPARE(outputs.size(), 2);
    const auto bothOutputsKey = workspace()->outputLayoutId();
    const RectF floating(42, 67, 420, 300);
    const RectF cell(650, 25, 600, 440);
    const RectF alternate(90, 99, 480, 320);
    const RectF ordinary(66, 78, 360, 240);
    const RectF moved(ordinary.topLeft(), floating.size());
    const RectF resized(floating.topLeft(), ordinary.size());

    std::unique_ptr<KWayland::Client::Surface> surface(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface(Test::createXdgToplevelSurface(surface.get()));
    shellSurface->set_app_id(QStringLiteral("org.example.stack-window"));
    auto window = Test::renderAndWaitForShown(surface.get(), floating.size().toSize(), Qt::blue);
    QVERIFY(window);
    window->move(floating.topLeft());
    QVERIFY(Test::waylandSync());
    QCOMPARE(window->frameGeometry(), floating);
    QCOMPARE(window->output()->backendOutput(), outputs[0]);

    std::unique_ptr<KWayland::Client::Surface> masterSurface(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> masterShell(Test::createXdgToplevelSurface(masterSurface.get()));
    // The Workspace writer survives across test rows, as do its per-app sequence watermarks.
    const auto key = QStringLiteral("org.example.stack-master-") + QString::fromLatin1(QTest::currentDataTag());
    masterShell->set_app_id(key);
    auto master = Test::renderAndWaitForShown(masterSurface.get(), QSize(100, 50), Qt::red);
    QVERIFY(master);
    QSignalSpy masterSpy(masterShell->xdgSurface(), &Test::XdgSurface::configureRequested);
    QVERIFY(masterSpy.wait());
    masterShell->xdgSurface()->ack_configure(masterSpy.last().at(0).value<quint32>());
    Test::render(masterSurface.get(), QSize(100, 50), Qt::red);
    QVERIFY(Test::waylandSync());

    // Reach the same facade and entry point as a script, not a separately constructed controller.
    QObject *wrapper = workspace()->scripting()->workspaceWrapper();
    const int facadeMethod = wrapper->metaObject()->indexOfMethod("transientTiling()");
    QVERIFY(facadeMethod >= 0);
    TransientTilingApi *api = nullptr;
    void *arguments[] = {&api};
    wrapper->qt_metacall(QMetaObject::InvokeMetaMethod, facadeMethod, arguments);
    QVERIFY(api);
    using Result = TransientTileController::Result;
    QObject provider;
    QString token;
    QVERIFY(QMetaObject::invokeMethod(api, "registerProvider", Q_RETURN_ARG(QString, token), Q_ARG(QObject *, &provider)));
    QVERIFY(!QUuid(token).isNull());
    bool tracked = false;
    QVERIFY(QMetaObject::invokeMethod(api, "trackWindow", Q_RETURN_ARG(bool, tracked), Q_ARG(Window *, master), Q_ARG(QString, key)));
    QVERIFY(tracked);
    int recorded = -1;
    QVERIFY(QMetaObject::invokeMethod(api, "record", Q_RETURN_ARG(int, recorded), Q_ARG(QString, token), Q_ARG(int, 1),
                                      Q_ARG(Window *, master), Q_ARG(QRectF, QRectF(master->frameGeometry())), Q_ARG(int, 1), Q_ARG(int, 0)));
    QCOMPARE(recorded, int(TransientPlacementWriter::Result::Accepted));
    const auto output = master->moveResizeOutput();
    auto desktop = VirtualDesktopManager::self()->currentDesktop(output);
    QVariantMap tree;
    QVERIFY(QMetaObject::invokeMethod(api, "createTile", Q_RETURN_ARG(QVariantMap, tree), Q_ARG(LogicalOutput *, output),
                                      Q_ARG(VirtualDesktop *, desktop), Q_ARG(QRectF, QRectF(0, 0, 0.5, 1))));
    QCOMPARE(tree.value(QStringLiteral("result")).toInt(), int(Result::Accepted));
    const int generation = tree.value(QStringLiteral("generation")).toInt();
    QVERIFY(generation > 0);
    const auto release = qScopeGuard([api, generation] {
        QMetaObject::invokeMethod(api, "releaseTile", Q_ARG(int, generation));
    });
    QRectF masterRect;
    QVERIFY(QMetaObject::invokeMethod(api, "masterWindowRect", Q_RETURN_ARG(QRectF, masterRect)));
    const RectF masterTile(masterRect);
    int admitted = -1;
    QVERIFY(QMetaObject::invokeMethod(api, "admitTile", Q_RETURN_ARG(int, admitted), Q_ARG(int, generation), Q_ARG(Window *, master),
                                      Q_ARG(QString, key), Q_ARG(QString, token)));
    QCOMPARE(admitted, int(Result::Accepted));
    QVERIFY(masterSpy.wait());
    masterShell->xdgSurface()->ack_configure(masterSpy.last().at(0).value<quint32>());
    Test::render(masterSurface.get(), masterTile.size().toSize(), Qt::red);
    QVERIFY(Test::waylandSync());
    QCOMPARE(master->frameGeometry(), masterTile);

    QSignalSpy toplevelSpy(shellSurface.get(), &Test::XdgToplevel::configureRequested);
    QSignalSpy surfaceSpy(shellSurface->xdgSurface(), &Test::XdgSurface::configureRequested);
    const auto waitForConfigure = [&](const RectF &geometry) {
        const QSize size = geometry.size().toSize();
        return QTest::qWaitFor([&] {
            return !surfaceSpy.isEmpty() && !toplevelSpy.isEmpty() && toplevelSpy.last().at(0).value<QSize>() == size;
        });
    };
    const auto commit = [&](const RectF &geometry) {
        if (!waitForConfigure(geometry)) {
            return false;
        }
        shellSurface->xdgSurface()->ack_configure(surfaceSpy.last().at(0).value<quint32>());
        Test::render(surface.get(), geometry.size().toSize(), Qt::cyan);
        return Test::waylandSync() && window->frameGeometry() == geometry;
    };
    const auto placeStackWindow = [api](int gen, Window *member, const QRectF &rect, const QString &providerToken) {
        int result = -100;
        QMetaObject::invokeMethod(api, "placeStackWindow", Q_RETURN_ARG(int, result),
                                  Q_ARG(int, gen), Q_ARG(Window *, member), Q_ARG(QRectF, rect), Q_ARG(QString, providerToken));
        return result;
    };
    QCOMPARE(placeStackWindow(generation + 1, window, QRectF(cell), token), int(Result::StaleGeneration));
    QCOMPARE(placeStackWindow(generation, window, QRectF(cell), QUuid::createUuid().toString()), int(Result::Refused));
    QCOMPARE(placeStackWindow(generation, master, QRectF(cell), token), int(Result::Ineligible));
    QCOMPARE(placeStackWindow(generation, window, QRectF(1250, 25, 600, 440), token), int(Result::InvalidGeometry));
    QCOMPARE(window->moveResizeGeometry(), floating);
    if (scenario == StackHistoryScenario::ReleaseInCallback || scenario == StackHistoryScenario::PlacementInCallback) {
        const bool releaseInCallback = scenario == StackHistoryScenario::ReleaseInCallback;
        const RectF newerCell(630, 35, 610, 430);
        bool entered = false;
        int nested = -1;
        const auto connection = connect(window, &Window::requestedGeometryChanged, this, [&] {
            if (entered) {
                return;
            }
            entered = true;
            if (releaseInCallback) {
                QMetaObject::invokeMethod(api, "releaseTile", Q_RETURN_ARG(int, nested), Q_ARG(int, generation));
            } else {
                nested = placeStackWindow(generation, window, QRectF(newerCell), token);
            }
        });
        const auto disconnect = qScopeGuard([connection] {
            QObject::disconnect(connection);
        });
        const int outer = placeStackWindow(generation, window, QRectF(cell), token);
        QCOMPARE(nested, int(Result::Accepted));
        bool hasTree = false;
        QVERIFY(QMetaObject::invokeMethod(api, "hasTree", Q_RETURN_ARG(bool, hasTree)));
        QCOMPARE(hasTree, !releaseInCallback);
        QCOMPARE(outer, int(Result::Superseded));
        QCOMPARE(window->moveResizeGeometry(), releaseInCallback ? cell : newerCell);
        // A request already staged under that tree stays automatic after teardown.
        QVERIFY(window->hasAutomaticStackPlacement());
        return;
    }
    if (scenario == StackHistoryScenario::UntileInFlight) {
        auto quickTile = workspace()->tileManager(window->moveResizeOutput())->quickTile(QuickTileFlag::Left);
        QVERIFY(quickTile);
        QVERIFY(quickTile->manage(window));
        QVERIFY(commit(quickTile->windowGeometry()));
        QCOMPARE(window->tile(), quickTile);
        QVERIFY(quickTile->unmanage(window));
        QCOMPARE(window->tile(), quickTile);
        QVERIFY(!window->requestedTile());
        QVERIFY(!quickTile->windows().contains(window));
        const RectF untileRequest = window->moveResizeGeometry();
        QCOMPARE(placeStackWindow(generation, window, QRectF(cell), token), int(Result::Ineligible));
        QCOMPARE(window->moveResizeGeometry(), untileRequest);
        QVERIFY(!window->hasAutomaticStackPlacement());
        return;
    }
    if (scenario == StackHistoryScenario::Ordinary) {
        window->moveResize(cell);
    } else {
        QCOMPARE(placeStackWindow(generation, window, QRectF(cell), token), int(Result::Accepted));
    }
    quint32 lateSerial = 0;
    if (lateCommit || moveBeforeCommit || resizeBeforeCommit) {
        QVERIFY(waitForConfigure(cell));
        lateSerial = surfaceSpy.last().at(0).value<quint32>();
        QCOMPARE(window->frameGeometry(), floating);
    } else {
        QVERIFY(commit(cell));
    }
    if (moveBeforeCommit) {
        window->move(moved.topLeft());
        QCOMPARE(window->frameGeometry(), moved);
        QCOMPARE(window->moveResizeGeometry(), moved);
        shellSurface->xdgSurface()->ack_configure(lateSerial);
        Test::render(surface.get(), cell.size().toSize(), Qt::cyan);
        QVERIFY(Test::waylandSync());
        QCOMPARE(window->moveResizeGeometry(), moved);
        QCOMPARE(window->pos(), moved.topLeft());
    }
    if (resizeBeforeCommit) {
        toplevelSpy.clear();
        surfaceSpy.clear();
        window->resize(resized.size());
        QCOMPARE(window->moveResizeGeometry(), resized);
        shellSurface->xdgSurface()->ack_configure(lateSerial);
        Test::render(surface.get(), cell.size().toSize(), Qt::cyan);
        QVERIFY(Test::waylandSync());
        QCOMPARE(window->moveResizeGeometry(), resized);
        QCOMPARE(window->pos(), resized.topLeft());
        QVERIFY(commit(resized));
    }
    if (scenario == StackHistoryScenario::NewerOrdinary) {
        toplevelSpy.clear();
        surfaceSpy.clear();
        window->moveResize(ordinary);
        QVERIFY(commit(ordinary));
        QVERIFY(!window->hasAutomaticStackPlacement());
    }
    if (scenario == StackHistoryScenario::SpontaneousResize) {
        const RectF movedCell(ordinary.topLeft(), cell.size());
        toplevelSpy.clear();
        surfaceSpy.clear();
        window->move(movedCell.topLeft());
        QCOMPARE(window->frameGeometry(), movedCell);
        // The move needs a configure to replace the stack origin even though the size matches.
        QVERIFY(commit(movedCell));
        Test::render(surface.get(), ordinary.size().toSize(), Qt::yellow);
        QVERIFY(Test::waylandSync());
        QCOMPARE(window->size(), ordinary.size());
        QCOMPARE(window->moveResizeGeometry(), window->frameGeometry());
        return;
    }

    OutputConfiguration disable;
    disable.changeSet(outputs[1])->enabled = false;
    QVERIFY(workspace()->applyOutputConfiguration(disable));
    QVERIFY(workspace()->outputLayoutId() != bothOutputsKey);
    QCOMPARE(window->output()->backendOutput(), outputs[0]);
    OutputConfiguration enable;
    enable.changeSet(outputs[1])->enabled = true;
    if (scenario == StackHistoryScenario::Rearrange) {
        // A mode restore field can create a partial tracker entry, but is not a placement.
        window->setGeometryRestore(ordinary);
        QVERIFY(workspace()->applyOutputConfiguration(enable));
        QVERIFY(commit(floating));
        toplevelSpy.clear();
        surfaceSpy.clear();
        QVERIFY(workspace()->applyOutputConfiguration(disable));
        // The one-output layout was first seen while the compositor was rearranging a cell.
        // It had no ordinary placement to save, so it must not replay that old cell now.
        QCOMPARE(window->moveResizeGeometry(), floating);
        return;
    }
    toplevelSpy.clear();
    surfaceSpy.clear();
    // Park at a different rectangle so remaining in the one-output position is not a pass.
    const RectF oneOutputPlacement = scenario == StackHistoryScenario::Automatic || lateCommit ? alternate : floating;
    window->moveResize(lateCommit ? floating : oneOutputPlacement);
    QVERIFY(!window->hasAutomaticStackPlacement());
    if (lateCommit) {
        // The restored size was already on screen, so the ordinary request moves the frame
        // synchronously. The old configure's late buffer can supply content but not placement.
        QCOMPARE(window->frameGeometry(), floating);
        shellSurface->xdgSurface()->ack_configure(lateSerial);
        Test::render(surface.get(), cell.size().toSize(), Qt::cyan);
        QVERIFY(Test::waylandSync());
        QCOMPARE(window->moveResizeGeometry(), floating);
        QCOMPARE(window->pos(), floating.topLeft());
        toplevelSpy.clear();
        surfaceSpy.clear();
        window->moveResize(oneOutputPlacement);
    }
    QVERIFY(commit(oneOutputPlacement));
    QVERIFY(!window->hasAutomaticStackPlacement());

    RectF expected = floating;
    switch (scenario) {
    case StackHistoryScenario::Ordinary:
        expected = cell;
        break;
    case StackHistoryScenario::NewerOrdinary:
        expected = ordinary;
        break;
    case StackHistoryScenario::MoveBeforeCommit:
        expected = moved;
        break;
    case StackHistoryScenario::ResizeBeforeCommit:
        expected = resized;
        break;
    default:
        break;
    }
    toplevelSpy.clear();
    surfaceSpy.clear();
    QVERIFY(workspace()->applyOutputConfiguration(enable));
    QCOMPARE(workspace()->outputLayoutId(), bothOutputsKey);
    QCOMPARE(window->moveResizeGeometry(), expected);
    if (window->frameGeometry() != expected) {
        QVERIFY(commit(expected));
    }
    QCOMPARE(window->frameGeometry(), expected);
}

void OutputChangesTest::testQuickTileUntileWindowRestoredAfterEnablingOutput()
{
    // This test verifies that a quick tiled window will be moved to
    // its original output and tile when the output is re-enabled
    // even if the window changed quick tile state
    const auto outputs = kwinApp()->outputBackend()->outputs();

    // start with only one output
    {
        OutputConfiguration config;
        auto changeSet = config.changeSet(outputs[1]);
        changeSet->enabled = false;
        QVERIFY(workspace()->applyOutputConfiguration(config));
    }

    // Create a window.
    std::unique_ptr<KWayland::Client::Surface> surface(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface(Test::createXdgToplevelSurface(surface.get()));
    auto window = Test::renderAndWaitForShown(surface.get(), QSize(100, 50), Qt::blue);
    QVERIFY(window);

    // kwin will send a configure event with the current state.
    QSignalSpy toplevelConfigureRequestedSpy(shellSurface.get(), &Test::XdgToplevel::configureRequested);
    QSignalSpy surfaceConfigureRequestedSpy(shellSurface->xdgSurface(), &Test::XdgSurface::configureRequested);
    QVERIFY(surfaceConfigureRequestedSpy.wait());
    QCOMPARE(toplevelConfigureRequestedSpy.last().at(0).value<QSize>(), QSize(100, 50));
    shellSurface->xdgSurface()->ack_configure(surfaceConfigureRequestedSpy.last().at(0).value<quint32>());
    Test::render(surface.get(), QSize(100, 50), Qt::blue);

    const RectF originalGeometry = window->frameGeometry();

    // add a second output
    {
        OutputConfiguration config;
        auto changeSet = config.changeSet(outputs[1]);
        changeSet->enabled = true;
        QVERIFY(workspace()->applyOutputConfiguration(config));
    }

    // Move the window to the second output and tile it to the right.
    QSignalSpy frameGeometryChangedSpy(window, &Window::frameGeometryChanged);
    window->move(QPointF(1280 + 50, 100));
    window->setQuickTileModeAtCurrentPosition(QuickTileFlag::Right);
    QVERIFY(surfaceConfigureRequestedSpy.wait());
    QCOMPARE(toplevelConfigureRequestedSpy.last().at(0).value<QSize>(), QSize(1280 / 2, 1024));
    shellSurface->xdgSurface()->ack_configure(surfaceConfigureRequestedSpy.last().at(0).value<quint32>());
    Test::render(surface.get(), QSize(1280 / 2, 1024), Qt::blue);
    QVERIFY(frameGeometryChangedSpy.wait());
    const RectF rightQuickTileGeom = RectF(1280 + 1280 / 2, 0, 1280 / 2, 1024);
    QCOMPARE(window->frameGeometry(), rightQuickTileGeom);
    QCOMPARE(window->moveResizeGeometry(), rightQuickTileGeom);
    QCOMPARE(window->output()->backendOutput(), outputs[1]);
    QCOMPARE(window->quickTileMode(), QuickTileFlag::Right);
    QCOMPARE(window->requestedQuickTileMode(), QuickTileFlag::Right);
    QCOMPARE(window->geometryRestore(), RectF(1280 + 50, 100, 100, 50));

    // remove the second output again
    {
        OutputConfiguration config;
        auto changeSet = config.changeSet(outputs[1]);
        changeSet->enabled = false;
        QVERIFY(workspace()->applyOutputConfiguration(config));
    }

    // the window should now be untiled, and put back in its original position
    QVERIFY(surfaceConfigureRequestedSpy.wait());
    QCOMPARE(toplevelConfigureRequestedSpy.last().at(0).value<QSize>(), QSize(100, 50));
    shellSurface->xdgSurface()->ack_configure(surfaceConfigureRequestedSpy.last().at(0).value<quint32>());
    Test::render(surface.get(), QSize(100, 50), Qt::blue);
    QVERIFY(frameGeometryChangedSpy.wait());
    QCOMPARE(window->frameGeometry(), originalGeometry);
    QCOMPARE(window->requestedQuickTileMode(), QuickTileFlag::None);

    // add the second output again
    {
        OutputConfiguration config;
        auto changeSet = config.changeSet(outputs[1]);
        changeSet->enabled = true;
        QVERIFY(workspace()->applyOutputConfiguration(config));
    }

    // the window should now be put back into the tile on the second output
    QVERIFY(surfaceConfigureRequestedSpy.wait());
    QCOMPARE(toplevelConfigureRequestedSpy.last().at(0).value<QSize>(), QSize(1280 / 2, 1024));
    shellSurface->xdgSurface()->ack_configure(surfaceConfigureRequestedSpy.last().at(0).value<quint32>());
    Test::render(surface.get(), QSize(1280 / 2, 1024), Qt::blue);
    QVERIFY(frameGeometryChangedSpy.wait());
    QCOMPARE(window->frameGeometry(), rightQuickTileGeom);
    QCOMPARE(window->moveResizeGeometry(), rightQuickTileGeom);
    QCOMPARE(window->output()->backendOutput(), outputs[1]);
    QCOMPARE(window->quickTileMode(), QuickTileFlag::Right);
    QCOMPARE(window->requestedQuickTileMode(), QuickTileFlag::Right);
    QCOMPARE(window->geometryRestore(), RectF(1280 + 50, 100, 100, 50));
}

void OutputChangesTest::testCustomTiledWindowRestoredAfterEnablingOutput_data()
{
    const auto outputs = workspace()->outputs();
    const size_t tileCount = workspace()->rootTile(outputs[1])->childTiles().size();

    QTest::addColumn<size_t>("tileIndex");
    for (size_t i = 0; i < tileCount; i++) {
        QTest::addRow("tile %lu", i) << i;
    }
}

void OutputChangesTest::testCustomTiledWindowRestoredAfterEnablingOutput()
{
    // This test verifies that a custom tiled window will be moved to
    // its original output and tile when the output is re-enabled

    const auto outputs = kwinApp()->outputBackend()->outputs();

    // start with only one output
    {
        OutputConfiguration config;
        auto changeSet = config.changeSet(outputs[1]);
        changeSet->enabled = false;
        QVERIFY(workspace()->applyOutputConfiguration(config));
    }

    // Create a window.
    std::unique_ptr<KWayland::Client::Surface> surface(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface(Test::createXdgToplevelSurface(surface.get()));
    const auto window = Test::renderAndWaitForShown(surface.get(), QSize(100, 50), Qt::blue);
    QVERIFY(window);

    // kwin will send a configure event with the activated state.
    QSignalSpy toplevelConfigureRequestedSpy(shellSurface.get(), &Test::XdgToplevel::configureRequested);
    QSignalSpy surfaceConfigureRequestedSpy(shellSurface->xdgSurface(), &Test::XdgSurface::configureRequested);
    QVERIFY(surfaceConfigureRequestedSpy.wait());

    const RectF originalGeometry = window->moveResizeGeometry();

    // Enable the right output
    {
        OutputConfiguration config;
        auto changeSet = config.changeSet(outputs[1]);
        changeSet->enabled = true;
        QVERIFY(workspace()->applyOutputConfiguration(config));
    }

    QFETCH(size_t, tileIndex);
    const RectF customTileGeom = workspace()->rootTile(workspace()->findOutput(outputs[1]))->childTiles()[tileIndex]->windowGeometry();

    // Move the window to the right monitor and put it in the middle tile.
    QSignalSpy frameGeometryChangedSpy(window, &Window::frameGeometryChanged);
    window->move(customTileGeom.topLeft() + QPointF(50, 50));
    const auto geomBeforeTiling = window->moveResizeGeometry();
    window->setQuickTileModeAtCurrentPosition(QuickTileFlag::Custom);

    QVERIFY(surfaceConfigureRequestedSpy.wait());
    QCOMPARE(toplevelConfigureRequestedSpy.last().at(0).value<QSize>(), customTileGeom.size().toSize());
    shellSurface->xdgSurface()->ack_configure(surfaceConfigureRequestedSpy.last().at(0).value<quint32>());
    Test::render(surface.get(), customTileGeom.size().toSize(), Qt::blue);
    QVERIFY(frameGeometryChangedSpy.wait());

    QCOMPARE(window->frameGeometry(), customTileGeom);
    QCOMPARE(window->moveResizeGeometry(), customTileGeom);
    QCOMPARE(window->output()->backendOutput(), outputs[1]);
    QCOMPARE(window->quickTileMode(), QuickTileFlag::Custom);
    QCOMPARE(window->requestedQuickTileMode(), QuickTileFlag::Custom);
    QCOMPARE(window->geometryRestore(), geomBeforeTiling);

    // Disable the right output.
    {
        OutputConfiguration config;
        auto changeSet = config.changeSet(outputs[1]);
        changeSet->enabled = false;
        QVERIFY(workspace()->applyOutputConfiguration(config));
    }

    // The window will be moved to the left monitor, and the original geometry restored
    QVERIFY(surfaceConfigureRequestedSpy.wait());
    QCOMPARE(toplevelConfigureRequestedSpy.last().at(0).value<QSize>(), originalGeometry.size().toSize());
    shellSurface->xdgSurface()->ack_configure(surfaceConfigureRequestedSpy.last().at(0).value<quint32>());
    Test::render(surface.get(), originalGeometry.size().toSize(), Qt::blue);
    QVERIFY(frameGeometryChangedSpy.wait());

    QCOMPARE(window->frameGeometry(), originalGeometry);
    QCOMPARE(window->moveResizeGeometry(), originalGeometry);
    QCOMPARE(window->output()->backendOutput(), outputs[0]);
    QCOMPARE(window->quickTileMode(), QuickTileFlag::None);
    QCOMPARE(window->requestedQuickTileMode(), QuickTileFlag::None);

    // Enable the right monitor again
    {
        OutputConfiguration config;
        auto changeSet = config.changeSet(outputs[1]);
        changeSet->enabled = true;
        QVERIFY(workspace()->applyOutputConfiguration(config));
    }

    // The window will be moved back to the right monitor, and put in the correct tile
    QVERIFY(surfaceConfigureRequestedSpy.wait());
    QCOMPARE(toplevelConfigureRequestedSpy.last().at(0).value<QSize>(), customTileGeom.size().toSize());
    shellSurface->xdgSurface()->ack_configure(surfaceConfigureRequestedSpy.last().at(0).value<quint32>());
    Test::render(surface.get(), customTileGeom.size().toSize(), Qt::blue);
    QVERIFY(frameGeometryChangedSpy.wait());

    QCOMPARE(window->frameGeometry(), customTileGeom);
    QCOMPARE(window->moveResizeGeometry(), customTileGeom);
    QCOMPARE(window->output()->backendOutput(), outputs[1]);
    QCOMPARE(window->quickTileMode(), QuickTileFlag::Custom);
    QCOMPARE(window->requestedQuickTileMode(), QuickTileFlag::Custom);
    QCOMPARE(window->geometryRestore(), geomBeforeTiling);
}

void OutputChangesTest::testWindowRestoredAfterChangingScale()
{
    // This test verifies that a window will be moved to its original position after changing the scale of an output

    const auto output = kwinApp()->outputBackend()->outputs().front();
    const auto logicalOutput = workspace()->findOutput(output);

    // Create a window.
    std::unique_ptr<KWayland::Client::Surface> surface(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface(Test::createXdgToplevelSurface(surface.get()));
    auto window = Test::renderAndWaitForShown(surface.get(), QSize(100, 50), Qt::blue);
    QVERIFY(window);

    // Move the window to the bottom right
    const QPointF originalPosition(logicalOutput->geometry().width() - window->width(), logicalOutput->geometry().height() - window->height());
    window->move(originalPosition);
    QCOMPARE(window->pos(), originalPosition);
    QCOMPARE(window->output()->backendOutput(), output);

    // change the scale of the output
    OutputConfiguration config1;
    {
        auto changeSet = config1.changeSet(output);
        changeSet->scaleSetting = 2;
    }
    QVERIFY(workspace()->applyOutputConfiguration(config1));

    // The window will be moved to still be in the monitor
    QCOMPARE(window->pos(), QPointF(logicalOutput->geometry().width() - window->width(), logicalOutput->geometry().height() - window->height()));
    QCOMPARE(window->output()->backendOutput(), output);

    // Change scale back
    OutputConfiguration config2;
    {
        auto changeSet = config2.changeSet(output);
        changeSet->scaleSetting = 1;
    }
    QVERIFY(workspace()->applyOutputConfiguration(config2));

    // The window will be moved back to where it was before
    QCOMPARE(window->pos(), originalPosition);
    QCOMPARE(window->output()->backendOutput(), output);
}

void OutputChangesTest::testLargeWindowRestoredAfterChangingScale()
{
    const auto output = kwinApp()->outputBackend()->outputs().front();
    auto surface = Test::createSurface();
    auto shellSurface = Test::createXdgToplevelSurface(surface.get());
    auto window = Test::renderAndWaitForShown(surface.get(), QSize(900, 700), Qt::blue);
    QVERIFY(window);
    window->move(QPointF(200, 160));
    const RectF original = window->frameGeometry();
    QCOMPARE(window->output()->backendOutput(), output);
    QVERIFY(window->output()->geometryF().contains(original));

    QSignalSpy configureRequested(shellSurface.get(), &Test::XdgToplevel::configureRequested);
    QSignalSpy surfaceConfigureRequested(shellSurface->xdgSurface(), &Test::XdgSurface::configureRequested);
    OutputConfiguration smaller;
    smaller.changeSet(output)->scaleSetting = 2;
    QVERIFY(workspace()->applyOutputConfiguration(smaller));
    const RectF reduced = window->moveResizeGeometry();
    QVERIFY(reduced.width() < original.width());
    QVERIFY(reduced.height() < original.height());
    QVERIFY(window->output()->geometryF().contains(reduced));
    QTRY_VERIFY(!surfaceConfigureRequested.isEmpty());
    QVERIFY(!configureRequested.isEmpty());
    QCOMPARE(configureRequested.last().at(0).value<QSize>(), reduced.size().toSize());
    shellSurface->xdgSurface()->ack_configure(surfaceConfigureRequested.last().at(0).value<quint32>());
    Test::render(surface.get(), reduced.size().toSize(), Qt::blue);
    QTRY_COMPARE(window->frameGeometry(), reduced);

    configureRequested.clear();
    surfaceConfigureRequested.clear();
    OutputConfiguration restored;
    restored.changeSet(output)->scaleSetting = 1;
    QVERIFY(workspace()->applyOutputConfiguration(restored));
    QCOMPARE(window->moveResizeGeometry(), original);
    QTRY_VERIFY(!surfaceConfigureRequested.isEmpty());
    QVERIFY(!configureRequested.isEmpty());
    QCOMPARE(configureRequested.last().at(0).value<QSize>(), original.size().toSize());
    shellSurface->xdgSurface()->ack_configure(surfaceConfigureRequested.last().at(0).value<quint32>());
    Test::render(surface.get(), original.size().toSize(), Qt::blue);
    QTRY_COMPARE(window->frameGeometry(), original);
}

void OutputChangesTest::testMaximizeStateRestoredAfterEnablingOutput_data()
{
    QTest::addColumn<MaximizeMode>("maximizeMode");
    QTest::addRow("Vertical Maximization") << MaximizeMode::MaximizeVertical;
    QTest::addRow("Horizontal Maximization") << MaximizeMode::MaximizeHorizontal;
    QTest::addRow("Full Maximization") << MaximizeMode::MaximizeFull;
}

void OutputChangesTest::testMaximizeStateRestoredAfterEnablingOutput()
{
    // This test verifies that the window state will get restored after disabling and enabling an output,
    // even if its maximize state changed in the process

    QFETCH(MaximizeMode, maximizeMode);

    const auto outputs = kwinApp()->outputBackend()->outputs();

    // Disable the right output
    {
        OutputConfiguration config;
        auto changeSet = config.changeSet(outputs[1]);
        changeSet->enabled = false;
        QVERIFY(workspace()->applyOutputConfiguration(config));
    }

    // Create a window.
    std::unique_ptr<KWayland::Client::Surface> surface(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface(Test::createXdgToplevelSurface(surface.get()));
    auto window = Test::renderAndWaitForShown(surface.get(), QSize(100, 50), Qt::blue);
    QVERIFY(window);

    // kwin will send a configure event with the activated state.
    QSignalSpy toplevelConfigureRequestedSpy(shellSurface.get(), &Test::XdgToplevel::configureRequested);
    QSignalSpy surfaceConfigureRequestedSpy(shellSurface->xdgSurface(), &Test::XdgSurface::configureRequested);
    QVERIFY(surfaceConfigureRequestedSpy.wait());

    const RectF originalGeometry = window->moveResizeGeometry();

    // Enable the right output
    {
        OutputConfiguration config;
        auto changeSet = config.changeSet(outputs[1]);
        changeSet->enabled = true;
        QVERIFY(workspace()->applyOutputConfiguration(config));
    }

    // Move the window to the right monitor and make it maximized.
    QSignalSpy frameGeometryChangedSpy(window, &Window::frameGeometryChanged);
    window->move(QPointF(1280 + 50, 100));
    window->maximize(maximizeMode);
    QVERIFY(surfaceConfigureRequestedSpy.wait());
    shellSurface->xdgSurface()->ack_configure(surfaceConfigureRequestedSpy.last().at(0).value<quint32>());
    Test::render(surface.get(), toplevelConfigureRequestedSpy.last().at(0).value<QSize>(), Qt::blue);
    QVERIFY(frameGeometryChangedSpy.wait());
    const auto maximizedGeometry = window->moveResizeGeometry();
    QCOMPARE(window->frameGeometry(), maximizedGeometry);
    QCOMPARE(window->output()->backendOutput(), outputs[1]);
    QCOMPARE(window->maximizeMode(), maximizeMode);
    QCOMPARE(window->requestedMaximizeMode(), maximizeMode);
    QCOMPARE(window->geometryRestore(), RectF(1280 + 50, 100, 100, 50));

    // Disable the right output
    {
        OutputConfiguration config;
        auto changeSet = config.changeSet(outputs[1]);
        changeSet->enabled = false;
        QVERIFY(workspace()->applyOutputConfiguration(config));
    }

    // The window will be moved to its prior position on the left monitor and unmaximized
    QVERIFY(surfaceConfigureRequestedSpy.wait());
    QCOMPARE(toplevelConfigureRequestedSpy.last().at(0).value<QSize>(), originalGeometry.size().toSize());
    shellSurface->xdgSurface()->ack_configure(surfaceConfigureRequestedSpy.last().at(0).value<quint32>());
    Test::render(surface.get(), originalGeometry.size().toSize(), Qt::blue);
    QVERIFY(frameGeometryChangedSpy.wait());
    QCOMPARE(window->frameGeometry(), originalGeometry);
    QCOMPARE(window->moveResizeGeometry(), originalGeometry);
    QCOMPARE(window->output()->backendOutput(), outputs[0]);
    QCOMPARE(window->maximizeMode(), MaximizeRestore);
    QCOMPARE(window->requestedMaximizeMode(), MaximizeRestore);

    // Enable the right output again
    {
        OutputConfiguration config;
        auto changeSet = config.changeSet(outputs[1]);
        changeSet->enabled = true;
        QVERIFY(workspace()->applyOutputConfiguration(config));
    }

    // The window will be moved back to the right monitor, maximized and the geometry restore will be updated
    QVERIFY(surfaceConfigureRequestedSpy.wait());
    QCOMPARE(toplevelConfigureRequestedSpy.last().at(0).value<QSize>(), maximizedGeometry.size());
    shellSurface->xdgSurface()->ack_configure(surfaceConfigureRequestedSpy.last().at(0).value<quint32>());
    Test::render(surface.get(), toplevelConfigureRequestedSpy.last().at(0).value<QSize>(), Qt::blue);
    QVERIFY(frameGeometryChangedSpy.wait());
    QCOMPARE(window->frameGeometry(), maximizedGeometry);
    QCOMPARE(window->moveResizeGeometry(), maximizedGeometry);
    QCOMPARE(window->output()->backendOutput(), outputs[1]);
    QCOMPARE(window->maximizeMode(), maximizeMode);
    QCOMPARE(window->requestedMaximizeMode(), maximizeMode);
    QCOMPARE(window->geometryRestore(), RectF(1280 + 50, 100, 100, 50));
}

void OutputChangesTest::testInvalidGeometryRestoreAfterEnablingOutput()
{
    // This test verifies that the geometry restore gets restore correctly, even if it's invalid

    const auto outputs = kwinApp()->outputBackend()->outputs();

    // Disable the right output
    {
        OutputConfiguration config;
        auto changeSet = config.changeSet(outputs[1]);
        changeSet->enabled = false;
        QVERIFY(workspace()->applyOutputConfiguration(config));
    }

    // Create a window.
    std::unique_ptr<KWayland::Client::Surface> surface(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface(Test::createXdgToplevelSurface(surface.get(), Test::CreationSetup::CreateOnly));
    shellSurface->set_maximized();
    {
        QSignalSpy surfaceConfigureRequestedSpy(shellSurface->xdgSurface(), &Test::XdgSurface::configureRequested);
        shellSurface->xdgSurface()->surface()->commit(KWayland::Client::Surface::CommitFlag::None);
        QVERIFY(surfaceConfigureRequestedSpy.wait());
        shellSurface->xdgSurface()->ack_configure(surfaceConfigureRequestedSpy.last().first().toUInt());
    }
    auto window = Test::renderAndWaitForShown(surface.get(), QSize(1280, 1024), Qt::blue);
    QVERIFY(window);
    QCOMPARE(window->maximizeMode(), MaximizeFull);

    const RectF originalGeometry = window->moveResizeGeometry();
    const RectF originalGeometryRestore = window->geometryRestore();

    // Enable the right output
    {
        OutputConfiguration config;
        auto changeSet = config.changeSet(outputs[1]);
        changeSet->enabled = true;
        QVERIFY(workspace()->applyOutputConfiguration(config));
    }

    // Move the window to the right monitor
    window->sendToOutput(workspace()->findOutput(outputs[1]));
    surface->commit(KWayland::Client::Surface::CommitFlag::None);
    QCOMPARE(window->frameGeometry(), RectF(1280, 0, 1280, 1024));
    QCOMPARE(window->moveResizeGeometry(), RectF(1280, 0, 1280, 1024));
    QCOMPARE(window->output()->backendOutput(), outputs[1]);
    QCOMPARE(window->requestedMaximizeMode(), MaximizeFull);
    QVERIFY(workspace()->findOutput(outputs[1])->geometry().contains(window->geometryRestore().topLeft().toPoint()));
    QCOMPARE(window->geometryRestore().size(), QSizeF(0, 0));

    const RectF rightGeometryRestore = window->geometryRestore();

    // Disable the right output
    {
        OutputConfiguration config;
        auto changeSet = config.changeSet(outputs[1]);
        changeSet->enabled = false;
        QVERIFY(workspace()->applyOutputConfiguration(config));
    }

    QSignalSpy toplevelConfigureRequestedSpy(shellSurface.get(), &Test::XdgToplevel::configureRequested);
    QSignalSpy surfaceConfigureRequestedSpy(shellSurface->xdgSurface(), &Test::XdgSurface::configureRequested);
    QSignalSpy frameGeometryChangedSpy(window, &Window::frameGeometryChanged);

    // The window will be moved to its prior position on the left monitor, and still maximized
    QCOMPARE(window->frameGeometry(), originalGeometry);
    QCOMPARE(window->moveResizeGeometry(), originalGeometry);
    QCOMPARE(window->output()->backendOutput(), outputs[0]);
    QCOMPARE(window->maximizeMode(), MaximizeFull);
    QCOMPARE(window->requestedMaximizeMode(), MaximizeFull);
    QVERIFY(workspace()->findOutput(outputs[0])->geometry().contains(window->geometryRestore().topLeft().toPoint()));
    QCOMPARE(window->geometryRestore(), originalGeometryRestore);

    // Enable the right output again
    {
        OutputConfiguration config;
        auto changeSet = config.changeSet(outputs[1]);
        changeSet->enabled = true;
        QVERIFY(workspace()->applyOutputConfiguration(config));
    }

    // The window will be moved back to the right monitor, maximized and the geometry restore will be updated
    QVERIFY(surfaceConfigureRequestedSpy.wait());
    QCOMPARE(toplevelConfigureRequestedSpy.last().at(0).value<QSize>(), workspace()->findOutput(outputs[1])->geometry().size());
    shellSurface->xdgSurface()->ack_configure(surfaceConfigureRequestedSpy.last().at(0).value<quint32>());
    Test::render(surface.get(), workspace()->findOutput(outputs[1])->geometry().size(), Qt::blue);
    QCOMPARE(window->frameGeometry(), RectF(1280, 0, 1280, 1024));
    QCOMPARE(window->moveResizeGeometry(), RectF(1280, 0, 1280, 1024));
    QCOMPARE(window->output()->backendOutput(), outputs[1]);
    QCOMPARE(window->maximizeMode(), MaximizeFull);
    QCOMPARE(window->requestedMaximizeMode(), MaximizeFull);
    QCOMPARE(window->geometryRestore(), rightGeometryRestore);
}

void OutputChangesTest::testMaximizedWindowDoesntDisappear_data()
{
    QTest::addColumn<MaximizeMode>("maximizeMode");
    QTest::addRow("Vertical Maximization") << MaximizeMode::MaximizeVertical;
    QTest::addRow("Horizontal Maximization") << MaximizeMode::MaximizeHorizontal;
    QTest::addRow("Full Maximization") << MaximizeMode::MaximizeFull;
}

void OutputChangesTest::testMaximizedWindowDoesntDisappear()
{
    // This test verifies that (vertically, horizontally) maximized windows don't get placed out of the screen
    // when the output they're on gets disabled or removed

    Test::setOutputConfig({
        Test::OutputInfo{
            .geometry = Rect(5120 / 3, 1440, 2256 / 1.3, 1504 / 1.3),
            .scale = 1.3,
            .internal = true,
        },
        Test::OutputInfo{
            .geometry = Rect(0, 0, 5120, 1440),
            .scale = 1,
            .internal = false,
        },
    });
    const auto outputs = kwinApp()->outputBackend()->outputs();
    QFETCH(MaximizeMode, maximizeMode);

    workspace()->setActiveOutput(workspace()->findOutput(outputs[1]));

    // Create a window.
    std::unique_ptr<KWayland::Client::Surface> surface(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface(Test::createXdgToplevelSurface(surface.get()));
    auto window = Test::renderAndWaitForShown(surface.get(), QSize(500, 300), Qt::blue);
    QVERIFY(window);

    // kwin will send a configure event with the activated state.
    QSignalSpy toplevelConfigureRequestedSpy(shellSurface.get(), &Test::XdgToplevel::configureRequested);
    QSignalSpy surfaceConfigureRequestedSpy(shellSurface->xdgSurface(), &Test::XdgSurface::configureRequested);
    QVERIFY(surfaceConfigureRequestedSpy.wait());

    window->move(workspace()->findOutput(outputs[1])->geometry().topLeft() + QPoint(3500, 500));
    const RectF originalGeometry = window->frameGeometry();
    QVERIFY(workspace()->findOutput(outputs[1])->geometryF().contains(originalGeometry));

    // vertically maximize the window
    QSignalSpy frameGeometryChangedSpy(window, &Window::frameGeometryChanged);
    window->maximize(maximizeMode);

    QVERIFY(surfaceConfigureRequestedSpy.wait());
    shellSurface->xdgSurface()->ack_configure(surfaceConfigureRequestedSpy.last().at(0).value<quint32>());
    Test::render(surface.get(), toplevelConfigureRequestedSpy.last().at(0).value<QSize>(), Qt::blue);
    QVERIFY(frameGeometryChangedSpy.wait());

    QCOMPARE(window->output()->backendOutput(), outputs[1]);
    const auto maximizedGeometry = window->moveResizeGeometry();
    QCOMPARE(window->frameGeometry(), maximizedGeometry);
    QCOMPARE(window->maximizeMode(), maximizeMode);
    QCOMPARE(window->requestedMaximizeMode(), maximizeMode);
    QCOMPARE(window->geometryRestore(), originalGeometry);

    // Disable the top output
    {
        OutputConfiguration config;
        auto changeSet0 = config.changeSet(outputs[0]);
        changeSet0->pos = QPoint(0, 0);
        auto changeSet = config.changeSet(outputs[1]);
        changeSet->enabled = false;
        QVERIFY(workspace()->applyOutputConfiguration(config));
    }

    // The window should be moved to the left output
    QVERIFY(surfaceConfigureRequestedSpy.wait());
    shellSurface->xdgSurface()->ack_configure(surfaceConfigureRequestedSpy.last().at(0).value<quint32>());
    Test::render(surface.get(), toplevelConfigureRequestedSpy.last().at(0).value<QSize>(), Qt::blue);
    QVERIFY(frameGeometryChangedSpy.wait());

    QCOMPARE(window->output()->backendOutput(), outputs[0]);
    QVERIFY(workspace()->findOutput(outputs[0])->geometryF().contains(window->frameGeometry()));
    QVERIFY(workspace()->findOutput(outputs[0])->geometryF().contains(window->moveResizeGeometry()));
    QCOMPARE(window->maximizeMode(), maximizeMode);
    QCOMPARE(window->requestedMaximizeMode(), maximizeMode);
}

void OutputChangesTest::testLaptopLidClosed()
{
    Test::setOutputConfig({
        Test::OutputInfo{
            .geometry = Rect(0, 0, 1280, 1024),
            .internal = true,
        },
        Test::OutputInfo{
            .geometry = Rect(1280, 0, 1280, 1024),
            .internal = false,
        },
    });
    const auto outputs = kwinApp()->outputBackend()->outputs();
    const auto internal = outputs.front();
    QVERIFY(internal->isInternal());
    const auto external = outputs.back();
    QVERIFY(!external->isInternal());

    auto lidSwitch = std::make_unique<Test::VirtualInputDevice>();
    lidSwitch->setLidSwitch(true);
    lidSwitch->setName("virtual lid switch");
    input()->addInputDevice(lidSwitch.get());

    auto timestamp = 1ms;
    Q_EMIT lidSwitch->switchToggle(SwitchState::Off, timestamp++, lidSwitch.get());
    QVERIFY(internal->isEnabled());
    QVERIFY(external->isEnabled());

    Q_EMIT lidSwitch->switchToggle(SwitchState::On, timestamp++, lidSwitch.get());
    QVERIFY(!internal->isEnabled());
    QVERIFY(external->isEnabled());

    Q_EMIT lidSwitch->switchToggle(SwitchState::Off, timestamp++, lidSwitch.get());
    QVERIFY(internal->isEnabled());
    QVERIFY(external->isEnabled());

    input()->removeInputDevice(lidSwitch.get());
}

#if KWIN_BUILD_X11
static X11Window *createX11Window(xcb_connection_t *connection, const Rect &geometry, std::function<void(xcb_window_t)> setup = {})
{
    xcb_window_t windowId = xcb_generate_id(connection);
    xcb_create_window(connection, XCB_COPY_FROM_PARENT, windowId, rootWindow(),
                      geometry.x(),
                      geometry.y(),
                      geometry.width(),
                      geometry.height(),
                      0, XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT, 0, nullptr);

    xcb_size_hints_t hints{};
    xcb_icccm_size_hints_set_position(&hints, 1, geometry.x(), geometry.y());
    xcb_icccm_size_hints_set_size(&hints, 1, geometry.width(), geometry.height());
    xcb_icccm_set_wm_normal_hints(connection, windowId, &hints);

    if (setup) {
        setup(windowId);
    }

    xcb_map_window(connection, windowId);
    xcb_flush(connection);

    QSignalSpy windowCreatedSpy(workspace(), &Workspace::windowAdded);
    if (!windowCreatedSpy.wait()) {
        return nullptr;
    }
    return windowCreatedSpy.last().first().value<X11Window *>();
}
#endif

void OutputChangesTest::testXwaylandScaleChange()
{
#if KWIN_BUILD_X11
    Test::setOutputConfig({
        Rect(0, 0, 1280, 1024),
        Rect(1280, 0, 1280, 1024),
    });
    const auto outputs = kwinApp()->outputBackend()->outputs();

    {
        OutputConfiguration config;
        config.changeSet(outputs[0])->scaleSetting = 2;
        config.changeSet(outputs[1])->scaleSetting = 1;
        QVERIFY(workspace()->applyOutputConfiguration(config));
    }
    QCOMPARE(kwinApp()->xwaylandScale(), 2);

    Test::XcbConnectionPtr c = Test::createX11Connection();
    QVERIFY(!xcb_connection_has_error(c.get()));
    X11Window *window = createX11Window(c.get(), Rect(0, 0, 100, 200));
    const RectF originalGeometry = window->frameGeometry();

    // disable the left output -> window gets moved to the right output
    {
        OutputConfiguration config;
        config.changeSet(outputs[0])->enabled = false;
        QVERIFY(workspace()->applyOutputConfiguration(config));
    }

    // the window should still have logical size of 100, 200
    QCOMPARE(kwinApp()->xwaylandScale(), 1);
    QCOMPARE(window->frameGeometry().size(), originalGeometry.size());

    // enable the left output again
    {
        OutputConfiguration config;
        config.changeSet(outputs[0])->enabled = true;
        QVERIFY(workspace()->applyOutputConfiguration(config));
    }

    // the window should be back in its original geometry
    QCOMPARE(kwinApp()->xwaylandScale(), 2);
    QCOMPARE(window->frameGeometry(), originalGeometry);
#endif
}

static QByteArray readEdid(const QString &path)
{
    QFile file(path);
    (void)file.open(QIODeviceBase::OpenModeFlag::ReadOnly);
    return file.readAll();
}

void OutputChangesTest::testGenerateConfigs_data()
{
    QTest::addColumn<DeviceType>("deviceType");
    QTest::addColumn<Test::OutputInfo>("outputInfo");
    QTest::addColumn<OutputModeline>("defaultMode");
    QTest::addColumn<double>("defaultScale");
    QTest::addColumn<bool>("defaultDDCValue");

    QTest::addRow("1080p 27\"")
        << DeviceType::Desktop
        << Test::OutputInfo{
               .geometry = Rect(0, 0, 1920, 1080),
               .internal = false,
               .physicalSizeInMM = QSize(598, 336),
               .modes = {OutputModeline(QSize(1920, 1080), 60000, OutputModeline::Flag::Preferred)},
           }
        << OutputModeline(QSize(1920, 1080), 60000ul, OutputModeline::Flag::Preferred) << 1.0 << true;

    QTest::addRow("2160p 27\"")
        << DeviceType::Desktop
        << Test::OutputInfo{
               .geometry = Rect(0, 0, 3840, 2160),
               .internal = false,
               .physicalSizeInMM = QSize(598, 336),
               .modes = {OutputModeline(QSize(3840, 2160), 60000, OutputModeline::Flag::Preferred)},
           }
        << OutputModeline(QSize(3840, 2160), 60000ul, OutputModeline::Flag::Preferred) << 1.70 << true;

    QTest::addRow("2160p invalid size")
        << DeviceType::Desktop
        << Test::OutputInfo{
               .geometry = Rect(0, 0, 3840, 2160),
               .internal = false,
               .physicalSizeInMM = QSize(),
               .modes = {OutputModeline(QSize(3840, 2160), 60000, OutputModeline::Flag::Preferred)},
           }
        << OutputModeline(QSize(3840, 2160), 60000ul, OutputModeline::Flag::Preferred) << 1.0 << true;

    QTest::addRow("2160p impossibly tiny size")
        << DeviceType::Desktop
        << Test::OutputInfo{
               .geometry = Rect(0, 0, 3840, 2160),
               .internal = false,
               .physicalSizeInMM = QSize(1, 1),
               .modes = {OutputModeline(QSize(3840, 2160), 60000, OutputModeline::Flag::Preferred)},
           }
        << OutputModeline(QSize(3840, 2160), 60000ul, OutputModeline::Flag::Preferred) << 1.0 << true;

    QTest::addRow("1080p 27\" with non-preferred high refresh option")
        << DeviceType::Desktop
        << Test::OutputInfo{
               .geometry = Rect(0, 0, 1920, 1080),
               .internal = false,
               .physicalSizeInMM = QSize(598, 336),
               .modes = {OutputModeline(QSize(1920, 1080), 60000, OutputModeline::Flag::Preferred), OutputModeline(QSize(1920, 1080), 120000, OutputModeline::Flags{})},
           }
        << OutputModeline(QSize(1920, 1080), 120000ul, OutputModeline::Flags{}) << 1.0 << true;

    QTest::addRow("2160p 27\" with 30Hz preferred mode")
        << DeviceType::Desktop
        << Test::OutputInfo{
               .geometry = Rect(0, 0, 3840, 2160),
               .internal = false,
               .physicalSizeInMM = QSize(598, 336),
               .modes = {OutputModeline(QSize(3840, 2160), 30000, OutputModeline::Flag::Preferred), OutputModeline(QSize(2560, 1440), 60000, OutputModeline::Flags{})},
           }
        << OutputModeline(QSize(2560, 1440), 60000ul, OutputModeline::Flags{}) << 1.0 << true;

    QTest::addRow("2160p 27\" with 30Hz preferred and a generated 60Hz mode")
        << DeviceType::Desktop
        << Test::OutputInfo{
               .geometry = Rect(0, 0, 3840, 2160),
               .internal = false,
               .physicalSizeInMM = QSize(598, 336),
               .modes = {OutputModeline(QSize(3840, 2160), 30000, OutputModeline::Flag::Preferred), OutputModeline(QSize(2560, 1440), 60000, OutputModeline::Flag::Generated)},
           }
        << OutputModeline(QSize(3840, 2160), 30000ul, OutputModeline::Flag::Preferred) << 1.70 << true;

    QTest::addRow("1440p 32:9 49\" with two preferred modes")
        << DeviceType::Desktop
        << Test::OutputInfo{
               .geometry = Rect(0, 0, 5120, 1440),
               .internal = false,
               .physicalSizeInMM = QSize(1190, 340),
               .modes = {OutputModeline(QSize(3840, 1080), 120000, OutputModeline::Flag::Preferred), OutputModeline(QSize(5120, 1440), 120000, OutputModeline::Flag::Preferred)},
           }
        << OutputModeline(QSize(5120, 1440), 120000ul, OutputModeline::Flag::Preferred) << 1.0 << true;

    QTest::addRow("2160p 32:9 57\" with non-native preferred mode")
        << DeviceType::Desktop
        << Test::OutputInfo{
               .geometry = Rect(0, 0, 7680, 2160),
               .internal = false,
               .physicalSizeInMM = QSize(1400, 400),
               .modes = {OutputModeline(QSize(3840, 1080), 60000, OutputModeline::Flag::Preferred), OutputModeline(QSize(7680, 2160), 120000, OutputModeline::Flags{})},
           }
        << OutputModeline(QSize(7680, 2160), 120000ul, OutputModeline::Flags{}) << 1.45 << true;

    QTest::addRow("Framework 1920p 13.5\"")
        << DeviceType::Laptop
        << Test::OutputInfo{
               .geometry = Rect(0, 0, 2880, 1920),
               .internal = true,
               .physicalSizeInMM = QSize(285, 190),
               .modes = {OutputModeline(QSize(2880, 1920), 120000, OutputModeline::Flag::Preferred)},
           }
        << OutputModeline(QSize(2880, 1920), 120000, OutputModeline::Flag::Preferred) << 2.0 << true;

    QTest::addRow("DELL XPS 13 1080p 13\"")
        << DeviceType::Laptop
        << Test::OutputInfo{
               .geometry = Rect(0, 0, 1920, 1080),
               .internal = true,
               .physicalSizeInMM = QSize(293, 162),
               .modes = {OutputModeline(QSize(1920, 1080), 60000, OutputModeline::Flag::Preferred)},
           }
        << OutputModeline(QSize(1920, 1080), 60000, OutputModeline::Flag::Preferred) << 1.35 << true;

    QTest::addRow("DELL XPS 13 2160p 13\"")
        << DeviceType::Laptop
        << Test::OutputInfo{
               .geometry = Rect(0, 0, 3840, 2160),
               .internal = true,
               .physicalSizeInMM = QSize(294, 165),
               .modes = {OutputModeline(QSize(3840, 2160), 60000, OutputModeline::Flag::Preferred)},
           }
        << OutputModeline(QSize(3840, 2160), 60000, OutputModeline::Flag::Preferred) << 2.65 << true;

    QTest::addRow("ThinkPad T14 2400p 14\"")
        << DeviceType::Laptop
        << Test::OutputInfo{
               .geometry = Rect(0, 0, 3840, 2400),
               .internal = true,
               .physicalSizeInMM = QSize(301, 188),
               .modes = {OutputModeline(QSize(3840, 2400), 60000, OutputModeline::Flag::Preferred)},
           }
        << OutputModeline(QSize(3840, 2400), 60000, OutputModeline::Flag::Preferred) << 2.60 << true;

    // the Steam Deck is considered a laptop because it has a (virtual) lid switch device
    QTest::addRow("SteamDeck OLED")
        << DeviceType::Laptop
        << Test::OutputInfo{
               .geometry = Rect(0, 0, 800, 1280),
               .internal = true,
               .physicalSizeInMM = QSize(100, 160),
               .modes = {OutputModeline(QSize(800, 1280), 90000, OutputModeline::Flag::Preferred)},
               .panelOrientation = OutputTransform::Kind::Rotate90,
           }
        << OutputModeline(QSize(800, 1280), 90000ul, OutputModeline::Flag::Preferred) << 1.0 << true;

    QTest::addRow("Legion Go S")
        << DeviceType::Handheld
        << Test::OutputInfo{
               .geometry = Rect(0, 0, 1920, 1080),
               .internal = true,
               .physicalSizeInMM = QSize(172, 107),
               .modes = {OutputModeline(QSize(1920, 1080), 60000, OutputModeline::Flag::Preferred)},
           }
        << OutputModeline(QSize(1920, 1080), 60000ul, OutputModeline::Flag::Preferred) << 1.5 << true;

    QTest::addRow("Pixel 3a")
        << DeviceType::Phone
        << Test::OutputInfo{
               .geometry = Rect(0, 0, 1080, 2220),
               .internal = true,
               .physicalSizeInMM = QSize(62, 128),
               .modes = {OutputModeline(QSize(1080, 2220), 60000, OutputModeline::Flags{}), OutputModeline(QSize(1080, 2220), 120000, OutputModeline::Flag::Preferred)},
           }
        << OutputModeline(QSize(1080, 2220), 120000ul, OutputModeline::Flag::Preferred) << 3.0 << true;

    QTest::addRow("OnePlus 6")
        << DeviceType::Phone
        << Test::OutputInfo{
               .geometry = Rect(0, 0, 1080, 2280),
               .internal = true,
               .physicalSizeInMM = QSize(68, 145),
               .modes = {OutputModeline(QSize(1080, 2280), 60000, OutputModeline::Flag::Preferred)},
           }
        << OutputModeline(QSize(1080, 2280), 60000ul, OutputModeline::Flag::Preferred) << 2.65 << true;

    QTest::addRow("Samsung Odyssey G5")
        << DeviceType::Desktop
        << Test::OutputInfo{
               .geometry = Rect(),
               .internal = false,
               .physicalSizeInMM = QSize(698, 393),
               .modes = {OutputModeline(QSize(2560, 1440), 164831, OutputModeline::Flag::Preferred)},
               .edid = readEdid(QFINDTESTDATA("data/Odyssey G5.bin")),
           }
        << OutputModeline(QSize(2560, 1440), 164831, OutputModeline::Flag::Preferred) << 1.0 << false;

    QTest::addRow("LG C4 77\"")
        << DeviceType::Desktop
        << Test::OutputInfo{
               .geometry = Rect(),
               .internal = false,
               .physicalSizeInMM = QSize(1600, 900),
               .modes = {OutputModeline(QSize(3840, 2160), 120000, OutputModeline::Flag::Preferred)},
           }
        << OutputModeline(QSize(3840, 2160), 120000, OutputModeline::Flag::Preferred) << 2.0 << true;

    QTest::addRow("Acer 24 CB242Ybmiprx")
        << DeviceType::Desktop
        << Test::OutputInfo{
               .geometry = QRect(),
               .internal = false,
               .physicalSizeInMM = QSize(527, 296),
               .modes = {
                   OutputModeline(QSize(1920, 1080), 60000, OutputModeline::Flag::Preferred),
                   OutputModeline(QSize(1920, 1080), 75000, OutputModeline::Flags{}),
                   OutputModeline(QSize(1920, 1080), 60000, OutputModeline::Flags{}),
                   OutputModeline(QSize(1920, 1080), 50000, OutputModeline::Flags{}),
                   OutputModeline(QSize(1680, 1050), 60000, OutputModeline::Flags{}),
                   OutputModeline(QSize(1280, 1024), 75000, OutputModeline::Flags{}),
                   OutputModeline(QSize(1280, 1024), 60000, OutputModeline::Flags{}),
                   OutputModeline(QSize(1440, 900), 50000, OutputModeline::Flags{}),
                   OutputModeline(QSize(1280, 960), 60000, OutputModeline::Flags{}),
                   OutputModeline(QSize(1920, 540), 60000, OutputModeline::Flags{}),
                   OutputModeline(QSize(1280, 800), 60000, OutputModeline::Flags{}),
                   OutputModeline(QSize(1152, 864), 75000, OutputModeline::Flags{}),
                   OutputModeline(QSize(1280, 720), 60000, OutputModeline::Flags{}),
               },
           }
        << OutputModeline(QSize(1920, 1080), 75000, OutputModeline::Flags{}) << 1.0 << true;

    QTest::addRow("Dell P2415Q")
        << DeviceType::Desktop
        << Test::OutputInfo{
               .geometry = Rect(0, 0, 3840, 2160),
               .internal = false,
               .physicalSizeInMM = QSize(527, 296),
               .modes = {
                   OutputModeline(QSize(3840, 2160), 60000, OutputModeline::Flag::Preferred),
               },
           }
        << OutputModeline(QSize(3840, 2160), 60000ul, OutputModeline::Flag::Preferred) << 2.0 << true;

    QTest::addRow("No preferred interlace")
        << DeviceType::Desktop
        << Test::OutputInfo{
               .geometry = QRect(),
               .internal = false,
               .physicalSizeInMM = QSize(527, 296),
               .modes = {
                   OutputModeline(QSize(1920, 1080), 60000, OutputModeline::Flag::Preferred),
                   OutputModeline(CvtModeline::generate(QSize(1920, 1080), 75000, false, true), OutputModeline::Flags{}),
               },
           }
        << OutputModeline(QSize(1920, 1080), 60000, OutputModeline::Flag::Preferred) << 1.0 << true;

    QTest::addRow("mixed-modes-without-preferred")
        << DeviceType::Desktop
        << Test::OutputInfo{
               .geometry = Rect(),
               .internal = false,
               .physicalSizeInMM = QSize(527, 296),
               .modes = {
                   OutputModeline(QSize(1920, 1080), 60000, OutputModeline::Flags{}),
                   OutputModeline(CvtModeline::generate(QSize(1920, 1080), 75000, false, true), OutputModeline::Flags{}),
               },
           }
        << OutputModeline(QSize(1920, 1080), 60000, OutputModeline::Flags{}) << 1.0 << true;

    QTest::addRow("preferred-after-filtered-mode")
        << DeviceType::Desktop
        << Test::OutputInfo{
               .geometry = Rect(),
               .internal = false,
               .physicalSizeInMM = QSize(527, 296),
               .modes = {
                   OutputModeline(CvtModeline::generate(QSize(1920, 1080), 75000, false, true), OutputModeline::Flags{}),
                   OutputModeline(QSize(1920, 1080), 60000, OutputModeline::Flag::Preferred),
               },
           }
        << OutputModeline(QSize(1920, 1080), 60000, OutputModeline::Flag::Preferred) << 1.0 << true;

    QTest::addRow("interlaced-only-without-preferred")
        << DeviceType::Desktop
        << Test::OutputInfo{
               .geometry = Rect(),
               .internal = false,
               .physicalSizeInMM = QSize(527, 296),
               .modes = {
                   OutputModeline(CvtModeline::generate(QSize(1920, 1080), 75000, false, true), OutputModeline::Flags{}),
               },
           }
        << OutputModeline(CvtModeline::generate(QSize(1920, 1080), 75000, false, true), OutputModeline::Flags{}) << 1.0 << true;

    QTest::addRow("interlaced-only-best-fallback")
        << DeviceType::Desktop
        << Test::OutputInfo{
               .geometry = Rect(),
               .internal = false,
               .physicalSizeInMM = QSize(527, 296),
               .modes = {
                   OutputModeline(CvtModeline::generate(QSize(1024, 768), 60000, false, true), OutputModeline::Flags{}),
                   OutputModeline(CvtModeline::generate(QSize(1920, 1080), 75000, false, true), OutputModeline::Flags{}),
               },
           }
        << OutputModeline(CvtModeline::generate(QSize(1920, 1080), 75000, false, true), OutputModeline::Flags{}) << 1.0 << true;
}

void OutputChangesTest::testGenerateConfigs()
{
    // Whether there is a lid switch input device is not a totally reliable way to determine if it's
    // a laptop, but on the other hand, we don't have any other better hints.
    QFETCH(DeviceType, deviceType);
    LidSwitch lidSwitch;
    if (deviceType == DeviceType::Laptop) {
        input()->addInputDevice(&lidSwitch);
    }
    const auto lidSwitchGuard = qScopeGuard([&]() {
        if (deviceType == DeviceType::Laptop) {
            input()->removeInputDevice(&lidSwitch);
        }
    });

    QFETCH(Test::OutputInfo, outputInfo);
    Test::setOutputConfig({outputInfo});

    // delete the previous config to avoid loading the config from workspace
    QFile(QStandardPaths::locate(QStandardPaths::ConfigLocation, QStringLiteral("kwinoutputconfig.json"))).remove();

    const auto outputs = kwinApp()->outputBackend()->outputs();
    OutputConfigurationStore configs;
    auto cfg = configs.queryConfig(outputs, false, AccelerometerOrientation::Undefined, false);
    QVERIFY(cfg.has_value());
    const auto [config, type] = *cfg;
    const auto outputConfig = config.constChangeSet(outputs.front());

    QFETCH(OutputModeline, defaultMode);

    const auto mode = outputConfig->currentMode;
    QVERIFY(mode);
    QCOMPARE(mode->size(), defaultMode.size());
    QCOMPARE(mode->refreshRate(), defaultMode.refreshRate());
    QCOMPARE(mode->flags(), defaultMode.flags());

    QFETCH(double, defaultScale);
    QVERIFY(outputConfig->scale);
    QCOMPARE(*outputConfig->scale, defaultScale);

    QFETCH(bool, defaultDDCValue);
    QCOMPARE(*outputConfig->allowDdcCi, defaultDDCValue);
}

void OutputChangesTest::testGeneratePartialConfigs()
{
    // This test verifies that adding an output to an existing configuration
    // keeps some properties of that configuration (position, priority)
    // instead of generating a completely new one

    // TODO change test API so it's possible to add outputs without also configuring them
    const auto outputBackend = qobject_cast<VirtualBackend *>(kwinApp()->outputBackend());
    outputBackend->setVirtualOutputs({
        VirtualBackend::OutputInfo{
            .size = QSize(1920, 1080),
            .edid = readEdid(QFINDTESTDATA("data/Odyssey G5.bin")),
            .edidIdentifierOverride = QByteArrayLiteral("GeneratePartialConfigs-1"),
        },
        VirtualBackend::OutputInfo{
            .size = QSize(1920, 1080),
            .edid = readEdid(QFINDTESTDATA("data/Odyssey G5.bin")),
            .edidIdentifierOverride = QByteArrayLiteral("GeneratePartialConfigs-2"),
        },
    });
    auto outputs = kwinApp()->outputBackend()->outputs();

    // workspace should have the outputs configured to be next to each other,
    // with default priority in the order of the outputs
    QCOMPARE(outputs[0]->position(), QPoint(0, 0));
    QCOMPARE(outputs[0]->priority(), 0);
    QCOMPARE(outputs[1]->position(), QPoint(1920, 0));
    QCOMPARE(outputs[1]->priority(), 1);

    {
        // change the priority values and positions
        OutputConfiguration config;
        *config.changeSet(outputs[0]) = OutputChangeSet{
            .pos = QPoint(0, 1080),
            .priority = 1,
        };
        *config.changeSet(outputs[1]) = OutputChangeSet{
            .pos = QPoint(500, 0),
            .priority = 0,
        };
        QVERIFY(workspace()->applyOutputConfiguration(config));
    }

    // now add another output
    outputBackend->setVirtualOutputs({
        VirtualBackend::OutputInfo{
            .size = QSize(1920, 1080),
            .edid = readEdid(QFINDTESTDATA("data/Odyssey G5.bin")),
            .edidIdentifierOverride = QByteArrayLiteral("GeneratePartialConfigs-1"),
        },
        VirtualBackend::OutputInfo{
            .size = QSize(1920, 1080),
            .edid = readEdid(QFINDTESTDATA("data/Odyssey G5.bin")),
            .edidIdentifierOverride = QByteArrayLiteral("GeneratePartialConfigs-2"),
        },
        VirtualBackend::OutputInfo{
            .size = QSize(1920, 1080),
        },
    });
    outputs = kwinApp()->outputBackend()->outputs();

    // position and priority should still be what we applied before
    QCOMPARE(outputs[0]->position(), QPoint(0, 1080));
    QCOMPARE(outputs[0]->priority(), 1);
    QCOMPARE(outputs[1]->position(), QPoint(500, 0));
    QCOMPARE(outputs[1]->priority(), 0);
    // the new output should also have sane default values
    QCOMPARE(outputs[2]->position(), QPoint(2420, 0));
    QCOMPARE(outputs[2]->priority(), 2);
}

void OutputChangesTest::testAutorotate_data()
{
    QTest::addColumn<OutputTransform::Kind>("panelOrientation");
    QTest::addColumn<AccelerometerOrientation>("orientation");
    QTest::addColumn<OutputTransform::Kind>("expectedRotation");

    QTest::addRow("panel orientation normal, no rotation") << OutputTransform::Kind::Normal << AccelerometerOrientation::TopUp << OutputTransform::Kind::Normal;
    QTest::addRow("panel orientation normal, rotated 90° right") << OutputTransform::Kind::Normal << AccelerometerOrientation::LeftUp << OutputTransform::Kind::Rotate90;
    QTest::addRow("panel orientation normal, rotated 180°") << OutputTransform::Kind::Normal << AccelerometerOrientation::TopDown << OutputTransform::Kind::Rotate180;
    QTest::addRow("panel orientation normal, rotated 90° left") << OutputTransform::Kind::Normal << AccelerometerOrientation::RightUp << OutputTransform::Kind::Rotate270;

    QTest::addRow("panel orientation left up, no rotation") << OutputTransform::Kind::Rotate90 << AccelerometerOrientation::TopUp << OutputTransform::Kind::Normal;
    QTest::addRow("panel orientation left up, rotated 90° right") << OutputTransform::Kind::Rotate90 << AccelerometerOrientation::LeftUp << OutputTransform::Kind::Rotate90;
    QTest::addRow("panel orientation left up, rotated 180°") << OutputTransform::Kind::Rotate90 << AccelerometerOrientation::TopDown << OutputTransform::Kind::Rotate180;
    QTest::addRow("panel orientation left up, rotated 90° left") << OutputTransform::Kind::Rotate90 << AccelerometerOrientation::RightUp << OutputTransform::Kind::Rotate270;

    QTest::addRow("panel orientation upside down, no rotation") << OutputTransform::Kind::Rotate180 << AccelerometerOrientation::TopUp << OutputTransform::Kind::Normal;
    QTest::addRow("panel orientation upside down, rotated 90° right") << OutputTransform::Kind::Rotate180 << AccelerometerOrientation::LeftUp << OutputTransform::Kind::Rotate90;
    QTest::addRow("panel orientation upside down, rotated 180°") << OutputTransform::Kind::Rotate180 << AccelerometerOrientation::TopDown << OutputTransform::Kind::Rotate180;
    QTest::addRow("panel orientation upside down, rotated 90° left") << OutputTransform::Kind::Rotate180 << AccelerometerOrientation::RightUp << OutputTransform::Kind::Rotate270;

    QTest::addRow("panel orientation right up, no rotation") << OutputTransform::Kind::Rotate270 << AccelerometerOrientation::TopUp << OutputTransform::Kind::Normal;
    QTest::addRow("panel orientation right up, rotated 90° right") << OutputTransform::Kind::Rotate270 << AccelerometerOrientation::LeftUp << OutputTransform::Kind::Rotate90;
    QTest::addRow("panel orientation right up, rotated 180°") << OutputTransform::Kind::Rotate270 << AccelerometerOrientation::TopDown << OutputTransform::Kind::Rotate180;
    QTest::addRow("panel orientation right up, rotated 90° left") << OutputTransform::Kind::Rotate270 << AccelerometerOrientation::RightUp << OutputTransform::Kind::Rotate270;
}

void OutputChangesTest::testAutorotate()
{
    // delete the previous config to avoid clashes between test runs
    QFile(QStandardPaths::locate(QStandardPaths::ConfigLocation, QStringLiteral("kwinoutputconfig.json"))).remove();

    QFETCH(OutputTransform::Kind, panelOrientation);
    Test::setOutputConfig({Test::OutputInfo{
        .geometry = Rect(0, 0, 1280, 1024),
        .internal = true,
        .physicalSizeInMM = QSize(598, 336),
        .modes = {OutputModeline(QSize(1280, 1024), 60000, OutputModeline::Flag::Preferred)},
        .panelOrientation = panelOrientation,
    }});

    QFETCH(AccelerometerOrientation, orientation);

    const auto outputs = kwinApp()->outputBackend()->outputs();
    OutputConfigurationStore configs;
    auto cfg = configs.queryConfig(outputs, false, orientation, true);
    QVERIFY(cfg.has_value());
    const auto [config, type] = *cfg;
    const auto outputConfig = config.constChangeSet(outputs.front());

    QCOMPARE(outputConfig->autoRotationPolicy, BackendOutput::AutoRotationPolicy::InTabletMode);

    QFETCH(OutputTransform::Kind, expectedRotation);
    QVERIFY(outputConfig->transform.has_value());
    QCOMPARE(outputConfig->transform->kind(), expectedRotation);
}

struct IdentificationData
{
    std::optional<QString> connectorName;
    QByteArray edid;
    std::optional<QByteArray> mstPath;
};

void OutputChangesTest::testSettingRestoration_data()
{
    QTest::addColumn<QList<IdentificationData>>("outputData");

    QTest::addRow("Same EDID ID, different hash") << QList{
        IdentificationData{
            .connectorName = std::nullopt,
            .edid = readEdid(QFINDTESTDATA("data/same serial number/edid.bin")),
            .mstPath = std::nullopt,
        },
        IdentificationData{
            .connectorName = std::nullopt,
            .edid = readEdid(QFINDTESTDATA("data/same serial number/edid2.bin")),
            .mstPath = std::nullopt,
        },
    };

    QTest::addRow("Same EDID") << QList{
        IdentificationData{
            .connectorName = QStringLiteral("connector1"),
            .edid = readEdid(QFINDTESTDATA("data/same serial number/edid.bin")),
            .mstPath = std::nullopt,
        },
        IdentificationData{
            .connectorName = QStringLiteral("connector2"),
            .edid = readEdid(QFINDTESTDATA("data/same serial number/edid.bin")),
            .mstPath = std::nullopt,
        },
    };

    QTest::addRow("No EDID") << QList{
        IdentificationData{
            .connectorName = QStringLiteral("connector1"),
            .edid = QByteArray{},
            .mstPath = std::nullopt,
        },
        IdentificationData{
            .connectorName = QStringLiteral("connector2"),
            .edid = QByteArray{},
            .mstPath = std::nullopt,
        },
    };

    QTest::addRow("One has EDID, the other doesn't") << QList{
        IdentificationData{
            .connectorName = QStringLiteral("connector1"),
            .edid = readEdid(QFINDTESTDATA("data/same serial number/edid.bin")),
            .mstPath = std::nullopt,
        },
        IdentificationData{
            .connectorName = QStringLiteral("connector2"),
            .edid = QByteArray{},
            .mstPath = std::nullopt,
        },
    };

    QTest::addRow("Same EDID, no connector names, different MST paths") << QList{
        IdentificationData{
            .connectorName = std::nullopt,
            .edid = readEdid(QFINDTESTDATA("data/same serial number/edid.bin")),
            .mstPath = QByteArrayLiteral("MST-1-1"),
        },
        IdentificationData{
            .connectorName = std::nullopt,
            .edid = readEdid(QFINDTESTDATA("data/same serial number/edid.bin")),
            .mstPath = QByteArrayLiteral("MST-1-2"),
        },
    };

    QTest::addRow("Same EDID ID, different hash, no connector names, different MST paths") << QList{
        IdentificationData{
            .connectorName = std::nullopt,
            .edid = readEdid(QFINDTESTDATA("data/same serial number/edid.bin")),
            .mstPath = QByteArrayLiteral("MST-1-1"),
        },
        IdentificationData{
            .connectorName = std::nullopt,
            .edid = readEdid(QFINDTESTDATA("data/same serial number/edid2.bin")),
            .mstPath = QByteArrayLiteral("MST-1-2"),
        },
    };

    QTest::addRow("No EDID, no connector names, different MST paths") << QList{
        IdentificationData{
            .connectorName = std::nullopt,
            .edid = QByteArray{},
            .mstPath = QByteArrayLiteral("MST-1-1"),
        },
        IdentificationData{
            .connectorName = std::nullopt,
            .edid = QByteArray{},
            .mstPath = QByteArrayLiteral("MST-1-2"),
        },
    };

    QTest::addRow("One EDID, the other not, no connector names, different MST paths") << QList{
        IdentificationData{
            .connectorName = std::nullopt,
            .edid = readEdid(QFINDTESTDATA("data/same serial number/edid.bin")),
            .mstPath = QByteArrayLiteral("MST-1-1"),
        },
        IdentificationData{
            .connectorName = std::nullopt,
            .edid = QByteArray{},
            .mstPath = QByteArrayLiteral("MST-1-2"),
        },
    };

    QTest::addRow("Only EDID hash, no connector names, no MST path") << QList{
        IdentificationData{
            .connectorName = std::nullopt,
            .edid = QByteArrayLiteral("bbbbbbbbbbbbbbbb"),
            .mstPath = std::nullopt,
        },
        IdentificationData{
            .connectorName = std::nullopt,
            .edid = QByteArrayLiteral("aaaaaaaaaaaaaaaa"),
            .mstPath = std::nullopt,
        },
    };

    QTest::addRow("One EDID ID, other only EDID hash") << QList{
        IdentificationData{
            .connectorName = std::nullopt,
            .edid = readEdid(QFINDTESTDATA("data/same serial number/edid.bin")),
            .mstPath = std::nullopt,
        },
        IdentificationData{
            .connectorName = std::nullopt,
            .edid = QByteArrayLiteral("aaaaaaaaaaaaaaaa"),
            .mstPath = std::nullopt,
        },
    };

    QTest::addRow("three outputs, two with the same EDID, with overlapping MST paths") << QList{
        IdentificationData{
            .connectorName = std::nullopt,
            .edid = readEdid(QFINDTESTDATA("data/same serial number/edid.bin")),
            .mstPath = QByteArrayLiteral("MST-1-1"),
        },
        IdentificationData{
            .connectorName = std::nullopt,
            .edid = readEdid(QFINDTESTDATA("data/same serial number/edid.bin")),
            .mstPath = QByteArrayLiteral("MST-1-2"),
        },
        IdentificationData{
            .connectorName = std::nullopt,
            .edid = readEdid(QFINDTESTDATA("data/same serial number/edid2.bin")),
            .mstPath = QByteArrayLiteral("MST-1-1"),
        },
    };
}

void OutputChangesTest::testSettingRestoration()
{
    // this test verifies that we restore configs correctly,
    // even if there's no unique EDID ID to match them with

    QFETCH(QList<IdentificationData>, outputData);

    const auto outputBackend = qobject_cast<VirtualBackend *>(kwinApp()->outputBackend());
    outputBackend->setVirtualOutputs(outputData | std::views::transform([](const IdentificationData &data) {
        return VirtualBackend::OutputInfo{
            .size = QSize(1280, 1024),
            .internal = false,
            .physicalSizeInMM = QSize(598, 336),
            .modes = {OutputModeline(QSize(1280, 1024), 60000, OutputModeline::Flag::Preferred)},
            .edid = data.edid,
            .edidIdentifierOverride = std::nullopt,
            .connectorName = data.connectorName,
            .mstPath = data.mstPath,
        };
    }) | std::ranges::to<QList>());

    OutputConfigurationStore *configurationStore = workspace()->outputConfigureStore();
    configurationStore->clear();

    auto outputs = kwinApp()->outputBackend()->outputs();

    QList<std::optional<QPoint>> outputPositions;
    {
        auto cfg = configurationStore->queryConfig(outputs, false, AccelerometerOrientation::Undefined, false);
        QVERIFY(cfg.has_value());
        auto [config, type] = *cfg;
        QVERIFY(workspace()->applyOutputConfiguration(config));
        for (const auto output : outputs) {
            outputPositions.push_back(config.constChangeSet(output)->pos);
        }
    }

    // the positions must be independent of the order of outputs in the list
    std::ranges::reverse(outputs);
    {
        auto cfg = configurationStore->queryConfig(outputs, false, AccelerometerOrientation::Undefined, false);
        QVERIFY(cfg.has_value());
        const auto [config, type] = *cfg;
        auto revertedPositions = outputPositions | std::views::reverse;
        for (int i = 0; i < outputs.size(); i++) {
            QCOMPARE(revertedPositions[i], config.constChangeSet(outputs[i])->pos);
        }
    }

    // this must work if one of the outputs is removed in between as well
    outputBackend->setVirtualOutputs({
        VirtualBackend::OutputInfo{
            .size = QSize(1280, 1024),
            .internal = false,
            .physicalSizeInMM = QSize(598, 336),
            .modes = {OutputModeline(QSize(1280, 1024), 60000, OutputModeline::Flag::Preferred)},
            .edid = outputData.back().edid,
            .edidIdentifierOverride = std::nullopt,
            .connectorName = outputData.back().connectorName,
            .mstPath = outputData.back().mstPath,
        },
    });

    // and add it again, with the inverted order
    outputBackend->setVirtualOutputs(outputData | std::views::reverse | std::views::transform([](const IdentificationData &data) {
        return VirtualBackend::OutputInfo{
            .size = QSize(1280, 1024),
            .internal = false,
            .physicalSizeInMM = QSize(598, 336),
            .modes = {OutputModeline(QSize(1280, 1024), 60000, OutputModeline::Flag::Preferred)},
            .edid = data.edid,
            .edidIdentifierOverride = std::nullopt,
            .connectorName = data.connectorName,
            .mstPath = data.mstPath,
        };
    }) | std::ranges::to<QList>());
    outputs = kwinApp()->outputBackend()->outputs();

    {
        auto cfg = configurationStore->queryConfig(outputs, false, AccelerometerOrientation::Undefined, false);
        QVERIFY(cfg.has_value());
        const auto [config, type] = *cfg;
        auto revertedPositions = outputPositions | std::views::reverse;
        for (int i = 0; i < outputs.size(); i++) {
            QCOMPARE(revertedPositions[i], config.constChangeSet(outputs[i])->pos);
        }
    }
}

void OutputChangesTest::testSettingRestoration_initialParsingFailure()
{
    // this test checks that when libdisplay-info fails to parse an EDID
    // and gets fixed later, we still pick the same settings as before

    const auto outputBackend = qobject_cast<VirtualBackend *>(kwinApp()->outputBackend());

    const auto edid = readEdid(QFINDTESTDATA("data/same serial number/edid.bin"));

    // first, libdisplay-info failed to parse the EDID and we don't have an EDID ID
    // note that this uses two displays with the same EDID,
    // to additionally test the case when EDID ID isn't unique when this happens
    outputBackend->setVirtualOutputs({
        VirtualBackend::OutputInfo{
            .size = QSize(1280, 1024),
            .internal = false,
            .physicalSizeInMM = QSize(598, 336),
            .modes = {
                OutputModeline(QSize(1280, 1024), 60000, OutputModeline::Flag::Preferred),
                OutputModeline(QSize(640, 480), 60000, OutputModeline::Flags{}),
            },
            .edid = edid,
            .edidIdentifierOverride = QByteArray(),
            .connectorName = std::nullopt,
            .mstPath = QByteArrayLiteral("MST-1-1"),
        },
        VirtualBackend::OutputInfo{
            .size = QSize(1280, 1024),
            .internal = false,
            .physicalSizeInMM = QSize(598, 336),
            .modes = {
                OutputModeline(QSize(1280, 1024), 60000, OutputModeline::Flag::Preferred),
                OutputModeline(QSize(640, 480), 60000, OutputModeline::Flags{}),
            },
            .edid = edid,
            .edidIdentifierOverride = QByteArray(),
            .connectorName = std::nullopt,
            .mstPath = QByteArrayLiteral("MST-1-2"),
        },
    });

    OutputConfigurationStore *configurationStore = workspace()->outputConfigureStore();
    configurationStore->clear();

    auto outputs = kwinApp()->outputBackend()->outputs();

    {
        // query the generated config, like KWin normally would
        auto cfg = configurationStore->queryConfig(outputs, false, AccelerometerOrientation::Undefined, false);
        QVERIFY(cfg.has_value());
        auto [config, type] = *cfg;
        QVERIFY(workspace()->applyOutputConfiguration(config));
        QCOMPARE(config.constChangeSet(outputs[0])->desiredMode->size(), QSize(1280, 1024));
    }
    {
        // change the mode, so that we know if a new config entry was generated
        OutputConfiguration config;
        const auto changeSet = config.changeSet(outputs[0]);
        changeSet->currentMode = outputs[0]->modes()[1]->modeline();
        changeSet->desiredMode = OutputModeline(QSize(640, 480), 60000);
        QVERIFY(workspace()->applyOutputConfiguration(config));
    }
    {
        // verify that querying the config also shows the changed mode
        // things could already go wrong here
        auto cfg = configurationStore->queryConfig(outputs, false, AccelerometerOrientation::Undefined, false);
        QVERIFY(cfg.has_value());
        auto [config, type] = *cfg;
        QCOMPARE(type, OutputConfigurationStore::ConfigType::Preexisting);
        QVERIFY(workspace()->applyOutputConfiguration(config));
        QCOMPARE(config.constChangeSet(outputs[0])->desiredMode->size(), QSize(640, 480));
    }

    // now libdisplay-info was updated, and we have an EDID ID for the same hash
    outputBackend->setVirtualOutputs({
        VirtualBackend::OutputInfo{
            .size = QSize(1280, 1024),
            .internal = false,
            .physicalSizeInMM = QSize(598, 336),
            .modes = {
                OutputModeline(QSize(1280, 1024), 60000, OutputModeline::Flag::Preferred),
                OutputModeline(QSize(640, 480), 60000, OutputModeline::Flags{}),
            },
            .edid = edid,
            .edidIdentifierOverride = std::nullopt,
            .connectorName = std::nullopt,
            .mstPath = QByteArrayLiteral("MST-1-1"),
        },
        VirtualBackend::OutputInfo{
            .size = QSize(1280, 1024),
            .internal = false,
            .physicalSizeInMM = QSize(598, 336),
            .modes = {
                OutputModeline(QSize(1280, 1024), 60000, OutputModeline::Flag::Preferred),
                OutputModeline(QSize(640, 480), 60000, OutputModeline::Flags{}),
            },
            .edid = edid,
            .edidIdentifierOverride = std::nullopt,
            .connectorName = std::nullopt,
            .mstPath = QByteArrayLiteral("MST-1-2"),
        },
    });
    outputs = kwinApp()->outputBackend()->outputs();

    {
        auto cfg = configurationStore->queryConfig(outputs, false, AccelerometerOrientation::Undefined, false);
        QVERIFY(cfg.has_value());
        const auto [config, type] = *cfg;
        QCOMPARE(config.constChangeSet(outputs[0])->desiredMode->size(), QSize(640, 480));
    }
}

void OutputChangesTest::testSettingRestoration_replacedMode()
{
    const auto outputBackend = qobject_cast<VirtualBackend *>(kwinApp()->outputBackend());
    outputBackend->setVirtualOutputs({
        VirtualBackend::OutputInfo{
            .size = QSize(1280, 1024),
            .internal = false,
            .physicalSizeInMM = QSize(598, 336),
            .modes = {
                OutputModeline(QSize(1280, 1024), 120'000, OutputModeline::Flag::Preferred),
                OutputModeline(QSize(1280, 1024), 60'000, OutputModeline::Flags{}),
                OutputModeline(QSize(1280, 1024), 60'000, OutputModeline::Flags{}),
            },
            .edid = QByteArray(),
            .edidIdentifierOverride = QByteArrayLiteral("ID"),
            .connectorName = std::nullopt,
            .mstPath = std::nullopt,
        },
    });

    OutputConfigurationStore *configurationStore = workspace()->outputConfigureStore();
    configurationStore->clear();

    const auto outputs = kwinApp()->outputBackend()->outputs();
    const auto output = outputs.front();

    {
        // first, select the second mode
        OutputConfiguration config;
        const auto changeSet = config.changeSet(output);
        changeSet->currentMode = output->modes()[1]->modeline();
        changeSet->desiredMode = OutputModeline(QSize(1280, 1024), 60000);
        QVERIFY(workspace()->applyOutputConfiguration(config));
    }

    // now, mark the mode as "removed". Its replacement is already in the mode list
    outputs[0]->modes()[1]->setRemoved();

    const auto opt = configurationStore->queryConfig(outputs, false, AccelerometerOrientation::Undefined, false);
    QVERIFY(opt.has_value());
    auto [config, type] = *opt;
    QVERIFY(workspace()->applyOutputConfiguration(config));

    // the preferred mode size and refresh rate should be the same,
    // and the third mode should be selected
    QCOMPARE(output->desiredMode(), OutputModeline(QSize(1280, 1024), 60000));
    QCOMPARE(output->currentMode(), output->modes()[2]);
}

void OutputChangesTest::testCursorRestoration()
{
    // This test verifies that the cursor gets put back to its original position
    // when output changes happen, even with edge barriers enabled
    options->setEdgeBarrier(100);

    Test::setOutputConfig({
        Test::OutputInfo{
            .geometry = Rect(0, 0, 2880, 1920),
            .scale = 1.6,
            .connectorName = QStringLiteral("eDP-1"),
        },
    });

    BackendOutput *tmp = kwinApp()->outputBackend()->createVirtualOutput("DP-1", "", QSize(5120, 1440), 1.0);

    auto outputs = kwinApp()->outputBackend()->outputs();

    OutputConfiguration config;
    config.changeSet(outputs[0])->pos = QPoint(1691, 1440);
    config.changeSet(outputs[1])->pos = QPoint(0, 0);
    QVERIFY(workspace()->applyOutputConfiguration(config));

    input()->pointer()->warp(outputs[0]->position() + QPoint(1500, 1000));

    // if an unrelated output is removed, the cursor should stay where it was
    // relative to the output it's on
    kwinApp()->outputBackend()->removeVirtualOutput(tmp);
    outputs = kwinApp()->outputBackend()->outputs();
    QCOMPARE(input()->pointer()->pos(), outputs[0]->position() + QPoint(1500, 1000));

    // same when it's added back
    tmp = kwinApp()->outputBackend()->createVirtualOutput("DP-1", "", QSize(5120, 1440), 1.0);
    outputs = kwinApp()->outputBackend()->outputs();
    QCOMPARE(input()->pointer()->pos(), outputs[0]->position() + QPoint(1500, 1000));
}

void OutputChangesTest::testEvacuateTiledWindowFromRemovedOutput_data()
{
    QTest::addColumn<QuickTileFlag>("tileMode");

    QTest::addRow("Not tiled") << QuickTileFlag::None;
    QTest::addRow("Quick Left") << QuickTileFlag::Left;
    QTest::addRow("Quick Right") << QuickTileFlag::Right;
    QTest::addRow("Quick Top") << QuickTileFlag::Top;
    QTest::addRow("Quick Bottom") << QuickTileFlag::Bottom;
    QTest::addRow("Custom") << QuickTileFlag::Custom;
}

void OutputChangesTest::testEvacuateTiledWindowFromRemovedOutput()
{
    Test::setOutputConfig({
        Test::OutputInfo{
            .geometry = Rect(0, 0, 5120, 1440),
            .internal = false,
        },
        Test::OutputInfo{
            .geometry = Rect(1705, 1440, 1800, 1200),
            .scale = 1.6,
            .internal = true,
        },
    });

    const auto outputs = kwinApp()->outputBackend()->outputs();
    const auto external = outputs[0];
    const auto internal = outputs[1];
    QVERIFY(!external->isInternal());

    // create a window on the external output
    workspace()->setActiveOutput(workspace()->findOutput(external));
    std::unique_ptr<KWayland::Client::Surface> surface(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface(Test::createXdgToplevelSurface(surface.get()));
    auto window = Test::renderAndWaitForShown(surface.get(), QSize(500, 300), Qt::blue);
    QVERIFY(window);

    // kwin will send a configure event with the active state.
    QSignalSpy toplevelConfigureRequestedSpy(shellSurface.get(), &Test::XdgToplevel::configureRequested);
    QSignalSpy surfaceConfigureRequestedSpy(shellSurface->xdgSurface(), &Test::XdgSurface::configureRequested);
    QSignalSpy tileChangedSpy(window, &Window::tileChanged);
    QSignalSpy frameCallback(surface.get(), &KWayland::Client::Surface::frameRendered);
    QVERIFY(surfaceConfigureRequestedSpy.wait());

    QVERIFY(workspace()->findOutput(external)->geometryF().contains(window->frameGeometry()));

    surface->setupFrameCallback();

    // possibly tile it
    QFETCH(QuickTileFlag, tileMode);
    if (tileMode != QuickTileFlag::None) {
        QSignalSpy frameGeometryChangedSpy(window, &Window::frameGeometryChanged);

        window->setQuickTileModeAtCurrentPosition(tileMode);
        QVERIFY(surfaceConfigureRequestedSpy.wait());
        shellSurface->xdgSurface()->ack_configure(surfaceConfigureRequestedSpy.last().at(0).value<quint32>());
        Test::render(surface.get(), toplevelConfigureRequestedSpy.last().at(0).value<QSize>(), Qt::blue);

        QVERIFY(frameGeometryChangedSpy.wait());
        QVERIFY(workspace()->findOutput(external)->geometryF().contains(window->frameGeometry()));
    }

    const RectF originalGeometry = window->frameGeometry();

    // now remove the external output
    {
        OutputConfiguration config;
        config.changeSet(external)->enabled = false;
        QVERIFY(workspace()->applyOutputConfiguration(config));
    }

    if (tileMode != QuickTileFlag::None) {
        // react to the configure event
        QSignalSpy frameGeometryChangedSpy(window, &Window::frameGeometryChanged);
        QVERIFY(surfaceConfigureRequestedSpy.wait());
        shellSurface->xdgSurface()->ack_configure(surfaceConfigureRequestedSpy.last().at(0).value<quint32>());

        // before committing, wait for the frame callback
        // like some real-world clients do (like Firefox)
        QVERIFY(frameCallback.count() || frameCallback.wait(100));

        Test::render(surface.get(), toplevelConfigureRequestedSpy.last().at(0).value<QSize>(), Qt::blue);
        QVERIFY(frameGeometryChangedSpy.wait());
    }

    // the window should be moved to be completely in the internal output
    QVERIFY(workspace()->findOutput(internal)->geometryF().contains(window->frameGeometry()));

    // when re-adding the output, the window should be back at its original spot
    {
        OutputConfiguration config;
        config.changeSet(external)->enabled = true;
        QVERIFY(workspace()->applyOutputConfiguration(config));
    }

    if (tileMode != QuickTileFlag::None) {
        // react to the configure event
        QSignalSpy frameGeometryChangedSpy(window, &Window::frameGeometryChanged);
        QVERIFY(surfaceConfigureRequestedSpy.wait());
        shellSurface->xdgSurface()->ack_configure(surfaceConfigureRequestedSpy.last().at(0).value<quint32>());
        Test::render(surface.get(), toplevelConfigureRequestedSpy.last().at(0).value<QSize>(), Qt::blue);
        QVERIFY(frameGeometryChangedSpy.wait());
    }

    QCOMPARE(window->frameGeometry(), originalGeometry);
}

void OutputChangesTest::testMirroring_data()
{
    QTest::addColumn<QSize>("resolution");
    QTest::addColumn<QPoint>("deviceOffset");

    QTest::addRow("1280x1200") << QSize(1280, 1200) << QPoint(0, 0);
    QTest::addRow("2000x1200") << QSize(2000, 1200) << QPoint(360, 0);
    QTest::addRow("800x1280") << QSize(800, 1280) << QPoint(0, 265);
}

void OutputChangesTest::testMirroring()
{
    QFETCH(QSize, resolution);
    QFETCH(QPoint, deviceOffset);

    Test::setOutputConfig({
        Test::OutputInfo{
            .geometry = Rect(0, 0, 1280, 1200),
            .scale = 1.0,
            .internal = true,
        },
        Test::OutputInfo{
            .geometry = Rect(QPoint(1280, 0), resolution),
            .scale = 1.0,
            .internal = false,
        },
    });

    BackendOutput *internal = kwinApp()->outputBackend()->outputs().front();
    BackendOutput *external = kwinApp()->outputBackend()->outputs().back();
    QVERIFY(internal->isInternal());
    QVERIFY(!external->isInternal());

    QCOMPARE(workspace()->outputs().size(), 2);

    {
        OutputConfiguration cfg;
        cfg.changeSet(external)->replicationSource = internal->uuid();
        QVERIFY(workspace()->applyOutputConfiguration(cfg));
    }

    QCOMPARE(workspace()->outputs().size(), 1);
    QCOMPARE(workspace()->outputs()[0]->backendOutput(), internal);
    QCOMPARE(workspace()->outputs()[0]->modeSize(), QSize(1280, 1200));
    QCOMPARE(internal->deviceOffset(), QPoint());
    QCOMPARE(external->deviceOffset(), deviceOffset);

    LidSwitch lidSwitch;
    input()->addInputDevice(&lidSwitch);

    auto timestamp = 1ms;
    Q_EMIT lidSwitch.switchToggle(SwitchState::On, timestamp++, &lidSwitch);
    QVERIFY(!internal->isEnabled());
    QVERIFY(external->isEnabled());
    QCOMPARE(external->deviceOffset(), QPoint());

    Q_EMIT lidSwitch.switchToggle(SwitchState::Off, timestamp++, &lidSwitch);
    QVERIFY(internal->isEnabled());
    QVERIFY(external->isEnabled());
    QCOMPARE(external->deviceOffset(), deviceOffset);

    input()->removeInputDevice(&lidSwitch);
}

#define COMPARE_RANGE(expression, value, uncertainty) \
    QCOMPARE_GE(expression, value - uncertainty);     \
    QCOMPARE_LE(expression, value + uncertainty);

void OutputChangesTest::testAutoBrightness()
{
    constexpr double eta = 0.001;
    // we don't need to be exact in all cases
    constexpr double laxEta = 0.02;

    AutoBrightnessCurve curve;
    curve.adjust(1.00, 100);
    COMPARE_RANGE(curve.sample(100), 1.00, eta);
    curve.adjust(0.75, 50);
    COMPARE_RANGE(curve.sample(50), 0.75, eta);
    curve.adjust(0.40, 10);
    COMPARE_RANGE(curve.sample(10), 0.40, eta);
    curve.adjust(0.20, 1);
    COMPARE_RANGE(curve.sample(1), 0.20, eta);

    COMPARE_RANGE(curve.sample(100), 1.00, eta);
    COMPARE_RANGE(curve.sample(50), 0.75, eta);
    COMPARE_RANGE(curve.sample(10), 0.40, eta);
    COMPARE_RANGE(curve.sample(1), 0.20, eta);

    // reduce brightness at higher lux values
    curve.adjust(0.40, 0);
    curve.adjust(0.20, 10);
    COMPARE_RANGE(curve.sample(10), 0.20, eta);

    // reduce brightness at zero lux
    curve.adjust(0.40, 0);
    curve.adjust(0.35, 0);
    curve.adjust(0.20, 0);
    COMPARE_RANGE(curve.sample(0), 0.20, eta);

    // increase brightness at zero lux
    curve.adjust(0.20, 0);
    curve.adjust(0.25, 0);
    curve.adjust(0.30, 0);
    curve.adjust(0.35, 0);
    COMPARE_RANGE(curve.sample(0), 0.35, eta);

    // higher luminance values should be unaffected by the changes at low brightness
    COMPARE_RANGE(curve.sample(100), 1.00, eta);
    COMPARE_RANGE(curve.sample(50), 0.75, eta);

    // reducing brightness at high luminance should work
    curve.adjust(0.8, 150);
    COMPARE_RANGE(curve.sample(150), 0.8, eta);
    // afterwards, slightly increased luminance should *not* make brightness jump to 100%
    COMPARE_RANGE(curve.sample(151), 0.8, laxEta);

    // same as above, but in the middle of the curve
    curve.adjust(0.4, 100);
    COMPARE_RANGE(curve.sample(100), 0.4, eta);
    COMPARE_RANGE(curve.sample(101), 0.4, laxEta);
}

void OutputChangesTest::testPerOutputDesktopsOutputToggle()
{
    // This test verifies per-output desktops work with output hotplugging/unplugging.

    const auto outputs = kwinApp()->outputBackend()->outputs();
    VirtualDesktopManager::self()->setPerOutputVirtualDesktops(true);
    VirtualDesktopManager::self()->setCount(3);
    const auto desktops = VirtualDesktopManager::self()->desktops();
    VirtualDesktopManager::self()->setCurrent(desktops[1], workspace()->outputs()[0]);
    VirtualDesktopManager::self()->setCurrent(desktops[2], workspace()->outputs()[1]);
    QCOMPARE(VirtualDesktopManager::self()->current(workspace()->outputs()[0]), desktops[1]->x11DesktopNumber());
    QCOMPARE(VirtualDesktopManager::self()->current(workspace()->outputs()[1]), desktops[2]->x11DesktopNumber());

    // Create a window.
    Test::XdgToplevelWindow window;
    QVERIFY(window.show());

    // Move the window to the right output.
    window.m_window->move(QPointF(1280 + 50, 100));
    window.m_window->setDesktops({desktops[2]});
    QCOMPARE(window.m_window->output()->backendOutput(), outputs[1]);
    QCOMPARE(window.m_window->frameGeometry(), RectF(1280 + 50, 100, 100, 100));
    QCOMPARE(window.m_window->desktops(), {desktops[2]});

    // Disable the right output.
    OutputConfiguration config1;
    {
        auto changeSet = config1.changeSet(outputs[1]);
        changeSet->enabled = false;
    }
    QVERIFY(workspace()->applyOutputConfiguration(config1));

    // The window will be moved to the left monitor.
    QCOMPARE(window.m_window->output()->backendOutput(), outputs[0]);
    QCOMPARE(window.m_window->frameGeometry(), RectF(50, 100, 100, 100));
    QCOMPARE(window.m_window->desktops(), {desktops[2]});

    // Enable the right monitor.
    OutputConfiguration config2;
    {
        auto changeSet = config2.changeSet(outputs[1]);
        changeSet->enabled = true;
    }
    QVERIFY(workspace()->applyOutputConfiguration(config2));

    // The window will be moved back to the right monitor.
    QCOMPARE(window.m_window->output()->backendOutput(), outputs[1]);
    QCOMPARE(window.m_window->frameGeometry(), RectF(1280 + 50, 100, 100, 100));
    QCOMPARE(window.m_window->desktops(), {desktops[2]});
}

void OutputChangesTest::testTemporaryDpmsHotplug()
{
    workspace()->outputConfigureStore()->clear();

    Test::setOutputConfig({
        Test::OutputInfo{
            .geometry = Rect(0, 0, 5120, 1440),
            .connectorName = QStringLiteral("TEST"),
        },
    });

    // warp the cursor so it's "off screen" with the placeholder output (which is 1920x1080)
    Test::pointerMotion(QPointF(5000, 1400), 0);

    // turn off the outputs
    workspace()->requestDpmsState(Workspace::DpmsState::Off);
    QCOMPARE(workspace()->dpmsState(), Workspace::DpmsState::AboutToTurnOff);
    QSignalSpy dpmsChanged(workspace(), &Workspace::dpmsStateChanged);
    QVERIFY(dpmsChanged.wait());
    QCOMPARE(workspace()->dpmsState(), Workspace::DpmsState::Off);

    // remove the output
    Test::setOutputConfig(QList<Test::OutputInfo>{});

    // displays should still be off
    QCOMPARE(workspace()->dpmsState(), Workspace::DpmsState::Off);

    // re-adding the output immediately should keep it off
    Test::setOutputConfig({
        Test::OutputInfo{
            .geometry = Rect(0, 0, 5120, 1440),
            .connectorName = QStringLiteral("TEST"),
        },
    });
    QCOMPARE(workspace()->dpmsState(), Workspace::DpmsState::Off);
}

void OutputChangesTest::testDpmsWakeDuringSleep()
{
    Test::setOutputConfig({
        Test::OutputInfo{
            .geometry = Rect(0, 0, 1280, 1024),
            .connectorName = QStringLiteral("TEST"),
        },
    });
    workspace()->requestDpmsState(Workspace::DpmsState::On);
    QCOMPARE(workspace()->dpmsState(), Workspace::DpmsState::On);

    // the system is about to suspend, so the outputs get turned off
    Q_EMIT kwinApp()->session()->aboutToSleep();
    QCOMPARE(workspace()->dpmsState(), Workspace::DpmsState::AboutToTurnOff);

    // user input while turning off must not wake the outputs again, otherwise
    // the suspend would stay delayed until the inhibitor times out
    quint32 timestamp = 1;
    Test::pointerMotion(QPointF(100, 100), timestamp++);
    Test::pointerButtonPressed(BTN_LEFT, timestamp++);
    Test::pointerButtonReleased(BTN_LEFT, timestamp++);
    QCOMPARE(workspace()->dpmsState(), Workspace::DpmsState::AboutToTurnOff);

    QSignalSpy dpmsChanged(workspace(), &Workspace::dpmsStateChanged);
    QVERIFY(dpmsChanged.wait());
    QCOMPARE(workspace()->dpmsState(), Workspace::DpmsState::Off);

    // after resuming, input wakes the outputs again
    Q_EMIT kwinApp()->session()->awoke();
    Test::pointerMotion(QPointF(200, 200), timestamp++);
    QCOMPARE(workspace()->dpmsState(), Workspace::DpmsState::On);
}

void OutputChangesTest::testTemporaryDpmsHotplugEnableChange()
{
    workspace()->outputConfigureStore()->clear();

    const auto outputs = {
        Test::OutputInfo{
            .geometry = Rect(0, 0, 1280, 1200),
            .connectorName = QStringLiteral("TEST-1"),
        },
        Test::OutputInfo{
            .geometry = Rect(0, 0, 1280, 1200),
            .connectorName = QStringLiteral("TEST-2"),
        },
    };
    Test::setOutputConfig(outputs);

    QCOMPARE(kwinApp()->outputBackend()->outputs()[0]->name(), QStringLiteral("TEST-1"));
    OutputConfiguration config;
    config.changeSet(kwinApp()->outputBackend()->outputs()[0])->enabled = false;
    QVERIFY(workspace()->applyOutputConfiguration(config));

    // turn off the outputs
    workspace()->requestDpmsState(Workspace::DpmsState::Off);
    QCOMPARE(workspace()->dpmsState(), Workspace::DpmsState::AboutToTurnOff);
    QSignalSpy dpmsChanged(workspace(), &Workspace::dpmsStateChanged);
    QVERIFY(dpmsChanged.wait());
    QCOMPARE(workspace()->dpmsState(), Workspace::DpmsState::Off);

    // remove the output
    Test::setOutputConfig(outputs | std::views::drop(1) | std::ranges::to<QList>());

    // displays should still be off
    QCOMPARE(workspace()->dpmsState(), Workspace::DpmsState::Off);

    // re-adding the output immediately should keep it off
    Test::setOutputConfig(outputs);
    QCOMPARE(workspace()->dpmsState(), Workspace::DpmsState::Off);
}

void OutputChangesTest::testDeletedWindowOutputUpdatedOnOutputRemoval()
{
    Test::setOutputConfig({
        Test::OutputInfo{.geometry = Rect(0, 0, 1280, 1024), .scale = 1.0},
        Test::OutputInfo{.geometry = Rect(1280, 0, 1280, 1024), .scale = 2.0},
    });
    const auto initialOutputs = workspace()->outputs();
    QCOMPARE(initialOutputs.size(), 2);
    LogicalOutput *firstOutput = initialOutputs[0];
    LogicalOutput *secondOutput = initialOutputs[1];

    // Case A: a window already marked deleted while held by a closing animation/screencast ref.
    std::unique_ptr<KWayland::Client::Surface> surfaceA(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellA(Test::createXdgToplevelSurface(surfaceA.get()));
    auto *windowA = Test::renderAndWaitForShown(surfaceA.get(), QSize(200, 100), Qt::blue);
    QVERIFY(windowA);
    windowA->move(QPointF(100, 100));
    QCOMPARE(windowA->output(), firstOutput);
    QCOMPARE(windowA->moveResizeOutput(), firstOutput);

    windowA->ref();
    const auto releaseA = qScopeGuard([windowA]() {
        windowA->unref();
    });
    windowA->destroyWindow();
    QVERIFY(windowA->isDeleted());
    QCOMPARE(windowA->output(), firstOutput);

    // Case B: a live window that closes inside setMoveResizeOutput() during desktopResized().
    std::unique_ptr<KWayland::Client::Surface> surfaceB(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellB(Test::createXdgToplevelSurface(surfaceB.get()));
    auto *windowB = Test::renderAndWaitForShown(surfaceB.get(), QSize(200, 100), Qt::green);
    QVERIFY(windowB);
    windowB->move(QPointF(150, 150));
    QCOMPARE(windowB->output(), firstOutput);
    QCOMPARE(windowB->moveResizeOutput(), firstOutput);

    bool closedMidUpdate = false;
    bool heldB = false;
    const auto releaseB = qScopeGuard([&heldB, windowB]() {
        if (heldB) {
            windowB->unref();
        }
    });
    QObject context;
    connect(windowB, &Window::nextTargetScaleChanged, &context, [&]() {
        if (!closedMidUpdate) {
            closedMidUpdate = true;
            windowB->ref();
            heldB = true;
            windowB->destroyWindow();
        }
    });

    // Disable the first output via OutputConfiguration so secondOutput stays live while firstOutput is freed.
    OutputConfiguration config;
    config.changeSet(firstOutput->backendOutput())->enabled = false;
    QVERIFY(workspace()->applyOutputConfiguration(config));
    context.deleteLater();

    QCOMPARE(workspace()->outputs().size(), 1);
    LogicalOutput *remaining = workspace()->outputs().front();
    QCOMPARE(remaining, secondOutput);
    QVERIFY(workspace()->outputs().contains(windowA->output()));
    QVERIFY(workspace()->outputs().contains(windowA->moveResizeOutput()));
    QCOMPARE(windowA->output(), remaining);
    QCOMPARE(windowA->moveResizeOutput(), remaining);

    QVERIFY(closedMidUpdate);
    QVERIFY(windowB->isDeleted());
    QVERIFY(workspace()->outputs().contains(windowB->output()));
    QVERIFY(workspace()->outputs().contains(windowB->moveResizeOutput()));
    QCOMPARE(windowB->output(), remaining);
    QCOMPARE(windowB->moveResizeOutput(), remaining);
}

void OutputChangesTest::testSendToOutputRebasesReleasedTransientFloating()
{
    const auto outputs = workspace()->outputs();
    QCOMPARE(outputs.size(), 2);
    LogicalOutput *leftOutput = outputs[0];
    LogicalOutput *rightOutput = outputs[1];

    // Case 1: released (Restoring) window with no tile transferred to another output.
    {
        std::unique_ptr<KWayland::Client::Surface> surface(Test::createSurface());
        std::unique_ptr<Test::XdgToplevel> shell(Test::createXdgToplevelSurface(surface.get()));
        shell->set_app_id(QStringLiteral("org.example.send-to-output-restoring"));
        QSignalSpy surfaceSpy(shell->xdgSurface(), &Test::XdgSurface::configureRequested);
        auto *window = Test::renderAndWaitForShown(surface.get(), QSize(400, 300), Qt::blue);
        QVERIFY(window);
        QVERIFY(surfaceSpy.wait());
        window->move(QPointF(200, 150));
        shell->xdgSurface()->ack_configure(surfaceSpy.last().at(0).value<quint32>());
        Test::render(surface.get(), QSize(400, 300), Qt::blue);
        QVERIFY(Test::waylandSync());
        const RectF floating = window->frameGeometry();
        QCOMPARE(floating, RectF(200, 150, 400, 300));

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        TransientPlacementWriter writer(dir.filePath(QStringLiteral("placementrc")));
        QObject provider;
        const auto token = writer.registerProvider(&provider);
        const auto id = window->internalId();
        const QString key = QStringLiteral("org.example.send-to-output-restoring");
        QVERIFY(writer.trackWindow(id, key));
        QCOMPARE(writer.record(token, 1, {id, QRectF(floating), 1, TransientPlacementWriter::Origin::Manual}),
                 TransientPlacementWriter::Result::Accepted);

        TransientTileController controller;
        auto *desktop = VirtualDesktopManager::self()->currentDesktop(leftOutput);
        QCOMPARE(controller.createTree(workspace()->tileManager(leftOutput), desktop, RectF(0, 0, 0.5, 1)),
                 TransientTileController::Result::Accepted);
        const auto snap = writer.snapshot();
        QCOMPARE(controller.admit(controller.generation(), window, &writer, token, key, snap.providerRevision, snap.mapRevision),
                 TransientTileController::Result::Accepted);
        QVERIFY(surfaceSpy.wait());
        const auto gen = window->ownedTransientPlacementGeneration();
        QVERIFY(gen != 0);

        // Detach-only release leaves the Restoring record with no requestedTile.
        QCOMPARE(controller.clearTree(controller.generation()), TransientTileController::Result::Accepted);
        QVERIFY(!window->requestedTile());
        QCOMPARE(window->requestedQuickTileMode(), QuickTileMode(QuickTileFlag::None));
        QCOMPARE(window->transientFloatingFrame(), floating);

        window->sendToOutput(rightOutput);
        QCOMPARE(window->moveResizeOutput(), rightOutput);
        QVERIFY2(rightOutput->geometryF().contains(window->transientFloatingFrame()),
                 qPrintable(QStringLiteral("floating stayed on old output: %1,%2 %3x%4")
                                .arg(window->transientFloatingFrame().x())
                                .arg(window->transientFloatingFrame().y())
                                .arg(window->transientFloatingFrame().width())
                                .arg(window->transientFloatingFrame().height())));
        QCOMPARE(window->transientFloatingFrame().topLeft(), QPointF(1280 + 200, 150));
    }

    // Case 2: quick-tiled window with a released (Restoring) record transferred to another output.
    {
        std::unique_ptr<KWayland::Client::Surface> surface(Test::createSurface());
        std::unique_ptr<Test::XdgToplevel> shell(Test::createXdgToplevelSurface(surface.get()));
        shell->set_app_id(QStringLiteral("org.example.send-to-output-quicktile"));
        QSignalSpy surfaceSpy(shell->xdgSurface(), &Test::XdgSurface::configureRequested);
        auto *window = Test::renderAndWaitForShown(surface.get(), QSize(400, 300), Qt::cyan);
        QVERIFY(window);
        QVERIFY(surfaceSpy.wait());
        window->move(QPointF(220, 160));
        shell->xdgSurface()->ack_configure(surfaceSpy.last().at(0).value<quint32>());
        Test::render(surface.get(), QSize(400, 300), Qt::cyan);
        QVERIFY(Test::waylandSync());
        const RectF floating = window->frameGeometry();

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        TransientPlacementWriter writer(dir.filePath(QStringLiteral("placementrc")));
        QObject provider;
        const auto token = writer.registerProvider(&provider);
        const auto id = window->internalId();
        const QString key = QStringLiteral("org.example.send-to-output-quicktile");
        QVERIFY(writer.trackWindow(id, key));
        QCOMPARE(writer.record(token, 1, {id, QRectF(floating), 1, TransientPlacementWriter::Origin::Manual}),
                 TransientPlacementWriter::Result::Accepted);

        TransientTileController controller;
        auto *desktop = VirtualDesktopManager::self()->currentDesktop(leftOutput);
        QCOMPARE(controller.createTree(workspace()->tileManager(leftOutput), desktop, RectF(0, 0, 0.5, 1)),
                 TransientTileController::Result::Accepted);
        const auto snap = writer.snapshot();
        QCOMPARE(controller.admit(controller.generation(), window, &writer, token, key, snap.providerRevision, snap.mapRevision),
                 TransientTileController::Result::Accepted);
        const auto gen = window->ownedTransientPlacementGeneration();
        QVERIFY(gen != 0);
        QCOMPARE(controller.clearTree(controller.generation()), TransientTileController::Result::Accepted);
        window->setQuickTileModeAtCurrentPosition(QuickTileFlag::Left);
        QCOMPARE(window->requestedQuickTileMode(), QuickTileMode(QuickTileFlag::Left));

        window->sendToOutput(rightOutput);
        QCOMPARE(window->moveResizeOutput(), rightOutput);
        QVERIFY(rightOutput->geometryF().contains(window->transientFloatingFrame()));
        QCOMPARE(window->transientFloatingFrame().topLeft(), QPointF(1280 + 220, 160));
    }
}

void OutputChangesTest::testActiveOutputUpdatedBeforeOutputRemovedAndReentrantRearrange()
{
    // Part A: activeOutput() must already point to a live output when outputRemoved() fires.
    const auto outputs = workspace()->outputs();
    QCOMPARE(outputs.size(), 2);
    LogicalOutput *removedOutput = outputs[0];
    workspace()->setActiveOutput(removedOutput);
    QCOMPARE(workspace()->activeOutput(), removedOutput);

    bool observedOutputRemoved = false;
    bool activeOutputValidDuringSignal = false;
    QObject signalContext;
    connect(workspace(), &Workspace::outputRemoved, &signalContext, [&](LogicalOutput *removed) {
        if (removed == removedOutput) {
            observedOutputRemoved = true;
            activeOutputValidDuringSignal = workspace()->outputs().contains(workspace()->activeOutput())
                && workspace()->activeOutput() != removed;
        }
    });

    Test::setOutputConfig({Rect(1280, 0, 1280, 1024)});
    QVERIFY(observedOutputRemoved);
    QVERIFY(activeOutputValidDuringSignal);

    // Part B: nested Workspace::rearrange() must not clear m_inRearrange for the outer loop.
    Test::destroyWaylandConnection();
    QVERIFY(Test::setupWaylandConnection(Test::AdditionalWaylandInterface::LayerShellV1));
    Test::setOutputConfig({Rect(0, 0, 1280, 1024)});

    // Create a top panel whose exclusive zone we will change to trigger outer and inner rearranges.
    auto panelSurface = Test::createSurface();
    auto panelShell = Test::createLayerSurfaceV1(panelSurface.get(), QStringLiteral("rearrange-panel"));
    panelShell->set_size(1280, 40);
    panelShell->set_anchor(Test::LayerSurfaceV1::anchor_top | Test::LayerSurfaceV1::anchor_left | Test::LayerSurfaceV1::anchor_right);
    panelShell->set_exclusive_zone(40);
    QSignalSpy panelConfigure(panelShell.get(), &Test::LayerSurfaceV1::configureRequested);
    panelSurface->commit(KWayland::Client::Surface::CommitFlag::None);
    QVERIFY(panelConfigure.wait());
    panelShell->ack_configure(panelConfigure.last().at(0).toUInt());
    auto *panelWindow = Test::renderAndWaitForShown(panelSurface.get(), QSize(1280, 40), Qt::black);
    QVERIFY(panelWindow);

    auto surface1 = Test::createSurface();
    auto shell1 = Test::createXdgToplevelSurface(surface1.get());
    auto *w1 = Test::renderAndWaitForShown(surface1.get(), QSize(200, 100), Qt::red);
    QVERIFY(w1);
    w1->move(QPointF(100, 40));

    auto surface2 = Test::createSurface();
    auto shell2 = Test::createXdgToplevelSurface(surface2.get());
    auto *w2 = Test::renderAndWaitForShown(surface2.get(), QSize(200, 100), Qt::blue);
    QVERIFY(w2);
    w2->move(QPointF(400, 40));

    bool nestedTriggered = false;
    bool w2ObservedInRearrange = false;
    QObject rearrangeContext;
    connect(w1, &Window::frameGeometryAboutToChange, &rearrangeContext, [&]() {
        if (!nestedTriggered && workspace()->inRearrange()) {
            nestedTriggered = true;
            // Mutate the panel's exclusive zone and run a nested rearrange synchronously.
            panelShell->set_exclusive_zone(80);
            panelSurface->commit(KWayland::Client::Surface::CommitFlag::None);
            Test::waylandSync();
            workspace()->rearrange();
        }
    });
    connect(w2, &Window::frameGeometryAboutToChange, &rearrangeContext, [&]() {
        if (nestedTriggered) {
            w2ObservedInRearrange = workspace()->inRearrange();
        }
    });

    panelShell->set_exclusive_zone(60);
    panelSurface->commit(KWayland::Client::Surface::CommitFlag::None);
    QVERIFY(Test::waylandSync());
    workspace()->rearrange();

    QVERIFY(nestedTriggered);
    QVERIFY(w2ObservedInRearrange);
    QVERIFY(!workspace()->inRearrange());
}

void OutputChangesTest::testOutputConfigurationStoreEmptyModes()
{
    class EmptyModesOutput final : public BackendOutput
    {
    public:
        std::expected<void, OutputError> testPresentation(const std::shared_ptr<OutputFrame> &) override
        {
            return {};
        }
        std::expected<void, OutputError> present(const QList<OutputLayer *> &, const std::shared_ptr<OutputFrame> &) override
        {
            return {};
        }
    };

    EmptyModesOutput emptyOutput;
    QVERIFY(emptyOutput.modes().isEmpty());

    OutputConfigurationStore store;
    const auto cfg = store.queryConfig({&emptyOutput}, false, AccelerometerOrientation::Undefined, false);
    QVERIFY(cfg.has_value());
    const auto &[config, type] = *cfg;
    const auto changeSet = config.constChangeSet(&emptyOutput);
    QVERIFY(changeSet);
    QVERIFY(!changeSet->currentMode.has_value());
    QCOMPARE(changeSet->enabled, std::optional<bool>(false));
}

} // namespace KWin

WAYLANDTEST_MAIN(KWin::OutputChangesTest)
#include "outputchanges_test.moc"
