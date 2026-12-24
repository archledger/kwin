/*
    KWin - the KDE window manager
    This file is part of the KDE project.

    SPDX-FileCopyrightText: 2019 David Edmundson <davidedmundson@kde.org>
    SPDX-FileCopyrightText: 2019 Vlad Zahorodnii <vlad.zahorodnii@kde.org>
    SPDX-FileCopyrightText: 2023 Natalie Clarius <natalie_clarius@yahoo.de>

    SPDX-License-Identifier: GPL-2.0-or-later
*/
#include "kwin_wayland_test.h"

#include "core/output.h"
#include "core/outputbackend.h"
#include "core/outputconfiguration.h"
#include "placement.h"
#include "pointer_input.h"
#include "tiles/transientplacementwriter.h"
#include "tiles/transienttilecontroller.h"
#include "virtualdesktops.h"
#include "wayland_server.h"
#include "window.h"
#include "workspace.h"

#include <KWayland/Client/compositor.h>
#include <KWayland/Client/shm_pool.h>
#include <KWayland/Client/surface.h>

using namespace KWin;

class TestPlacement : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void init();
    void cleanup();
    void initTestCase();

    void testPlaceSmart();
    void testPlaceMaximized();
    void testPlaceMaximizedLeavesFullscreen();
    void testPlaceCentered();
    void testPlaceUnderMouse();
    void testPlaceZeroCornered();
    void testPlaceRandom();
    void testFullscreen();
    void testCascadeIfCovering();
    void testCascadeIfCoveringIgnoreNonCovering();
    void testCascadeIfCoveringIgnoreOutOfArea();
    void testCascadeIfCoveringIgnoreAlreadyCovered();
    void testTitlebarOnScreen_data();
    void testTitlebarOnScreen();
    void testPlacementTrackerRestoreSurvivesReentrantRemoval();
    void testPlacementTrackerIgnoresAutomaticWorkspaceLayout();

private:
    void setPlacementPolicy(PlacementPolicy policy);
    struct WindowHandle
    {
        Window *window;
        std::unique_ptr<KWayland::Client::Surface> surface;
        std::unique_ptr<Test::XdgToplevel> shellSurface;
    };
    struct PlaceWindowResult
    {
        QSizeF initiallyConfiguredSize;
        Test::XdgToplevel::States initiallyConfiguredStates;
        RectF finalGeometry;
    };
    /*
     * Create a window and return relevant results for testing
     * defaultSize is the buffer size to use if the compositor returns an empty size in the first configure
     * event.
     */
    std::tuple<PlaceWindowResult, WindowHandle> createAndPlaceWindow(const QSize &defaultSize);
};

void TestPlacement::init()
{
    QVERIFY(Test::setupWaylandConnection(Test::AdditionalWaylandInterface::LayerShellV1));

    workspace()->setActiveOutput(QPoint(640, 512));
    KWin::input()->pointer()->warp(QPoint(640, 512));
}

void TestPlacement::cleanup()
{
    Test::destroyWaylandConnection();
}

void TestPlacement::initTestCase()
{
    qRegisterMetaType<KWin::Window *>();
    QVERIFY(waylandServer()->init(qAppName()));

    kwinApp()->setConfig(KSharedConfig::openConfig(QString(), KConfig::SimpleConfig));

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

void TestPlacement::setPlacementPolicy(PlacementPolicy policy)
{
    auto group = kwinApp()->config()->group(QStringLiteral("Windows"));
    group.writeEntry("Placement", Placement::policyToString(policy));
    group.sync();
    Workspace::self()->slotReconfigure();
}

std::tuple<TestPlacement::PlaceWindowResult, TestPlacement::WindowHandle> TestPlacement::createAndPlaceWindow(const QSize &defaultSize)
{
    PlaceWindowResult rc;

    // create a new window
    std::unique_ptr<KWayland::Client::Surface> surface = Test::createSurface();
    std::unique_ptr<Test::XdgToplevel> shellSurface = Test::createXdgToplevelSurface(surface.get(), Test::CreationSetup::CreateOnly);

    QSignalSpy toplevelConfigureRequestedSpy(shellSurface.get(), &Test::XdgToplevel::configureRequested);
    QSignalSpy surfaceConfigureRequestedSpy(shellSurface->xdgSurface(), &Test::XdgSurface::configureRequested);
    surface->commit(KWayland::Client::Surface::CommitFlag::None);
    surfaceConfigureRequestedSpy.wait();

    rc.initiallyConfiguredSize = toplevelConfigureRequestedSpy[0][0].toSize();
    rc.initiallyConfiguredStates = toplevelConfigureRequestedSpy[0][1].value<Test::XdgToplevel::States>();
    shellSurface->xdgSurface()->ack_configure(surfaceConfigureRequestedSpy[0][0].toUInt());

    QSizeF size = rc.initiallyConfiguredSize;

    if (size.isEmpty()) {
        size = defaultSize;
    }

    auto window = Test::renderAndWaitForShown(surface.get(), size.toSize(), Qt::red);

    rc.finalGeometry = window->frameGeometry();
    return {rc, WindowHandle{
                    .window = window,
                    .surface = std::move(surface),
                    .shellSurface = std::move(shellSurface),
                }};
}

void TestPlacement::testPlaceSmart()
{
    const auto outputs = workspace()->outputs();
    const QList<Rect> desiredGeometries{
        Rect(0, 0, 600, 500),
        Rect(600, 0, 600, 500),
        Rect(0, 500, 600, 500),
        Rect(600, 500, 600, 500),
        Rect(680, 524, 600, 500),
        Rect(680, 0, 600, 500),
        Rect(0, 524, 600, 500),
        Rect(0, 0, 600, 500),
    };

    setPlacementPolicy(PlacementSmart);

    std::vector<WindowHandle> handles;

    for (const Rect &desiredGeometry : desiredGeometries) {
        auto [windowPlacement, handle] = createAndPlaceWindow(QSize(600, 500));
        handles.push_back(std::move(handle));

        // smart placement shouldn't define a size on windows
        QCOMPARE(windowPlacement.initiallyConfiguredSize, QSize(0, 0));
        QCOMPARE(windowPlacement.finalGeometry.size(), QSize(600, 500));

        QVERIFY(outputs[0]->geometry().contains(windowPlacement.finalGeometry.toRect()));

        QCOMPARE(windowPlacement.finalGeometry.toRect(), desiredGeometry);
    }
}

void TestPlacement::testPlaceMaximized()
{
    setPlacementPolicy(PlacementMaximizing);

    // add a top panel
    std::unique_ptr<KWayland::Client::Surface> panelSurface{Test::createSurface()};
    std::unique_ptr<Test::LayerSurfaceV1> panelShellSurface{Test::createLayerSurfaceV1(panelSurface.get(), QStringLiteral("dock"))};
    panelShellSurface->set_size(1280, 20);
    panelShellSurface->set_anchor(Test::LayerSurfaceV1::anchor_top);
    panelShellSurface->set_exclusive_zone(20);
    panelSurface->commit(KWayland::Client::Surface::CommitFlag::None);
    QSignalSpy panelConfigureRequestedSpy(panelShellSurface.get(), &Test::LayerSurfaceV1::configureRequested);
    QVERIFY(panelConfigureRequestedSpy.wait());
    Test::renderAndWaitForShown(panelSurface.get(), panelConfigureRequestedSpy.last().at(1).toSize(), Qt::blue);

    std::vector<WindowHandle> handles;

    // all windows should be initially maximized with an initial configure size sent
    for (int i = 0; i < 4; i++) {
        auto [windowPlacement, handle] = createAndPlaceWindow(QSize(600, 500));
        QVERIFY(windowPlacement.initiallyConfiguredStates & Test::XdgToplevel::State::Maximized);
        QCOMPARE(windowPlacement.initiallyConfiguredSize, QSize(1280, 1024 - 20));
        QCOMPARE(windowPlacement.finalGeometry, RectF(0, 20, 1280, 1024 - 20)); // under the panel
        handles.push_back(std::move(handle));
    }
}

void TestPlacement::testPlaceMaximizedLeavesFullscreen()
{
    setPlacementPolicy(PlacementMaximizing);

    // add a top panel
    std::unique_ptr<KWayland::Client::Surface> panelSurface{Test::createSurface()};
    std::unique_ptr<Test::LayerSurfaceV1> panelShellSurface{Test::createLayerSurfaceV1(panelSurface.get(), QStringLiteral("dock"))};
    panelShellSurface->set_size(1280, 20);
    panelShellSurface->set_anchor(Test::LayerSurfaceV1::anchor_top);
    panelShellSurface->set_exclusive_zone(20);
    panelSurface->commit(KWayland::Client::Surface::CommitFlag::None);
    QSignalSpy panelConfigureRequestedSpy(panelShellSurface.get(), &Test::LayerSurfaceV1::configureRequested);
    QVERIFY(panelConfigureRequestedSpy.wait());
    Test::renderAndWaitForShown(panelSurface.get(), panelConfigureRequestedSpy.last().at(1).toSize(), Qt::blue);

    std::vector<WindowHandle> handles;

    // all windows should be initially fullscreen with an initial configure size sent, despite the policy
    for (int i = 0; i < 4; i++) {
        std::unique_ptr<KWayland::Client::Surface> surface = Test::createSurface();
        auto shellSurface = Test::createXdgToplevelSurface(surface.get(), Test::CreationSetup::CreateOnly);
        shellSurface->set_fullscreen(nullptr);
        QSignalSpy toplevelConfigureRequestedSpy(shellSurface.get(), &Test::XdgToplevel::configureRequested);
        QSignalSpy surfaceConfigureRequestedSpy(shellSurface->xdgSurface(), &Test::XdgSurface::configureRequested);
        surface->commit(KWayland::Client::Surface::CommitFlag::None);
        QVERIFY(surfaceConfigureRequestedSpy.wait());

        auto initiallyConfiguredSize = toplevelConfigureRequestedSpy[0][0].toSize();
        auto initiallyConfiguredStates = toplevelConfigureRequestedSpy[0][1].value<Test::XdgToplevel::States>();
        shellSurface->xdgSurface()->ack_configure(surfaceConfigureRequestedSpy[0][0].toUInt());

        auto window = Test::renderAndWaitForShown(surface.get(), initiallyConfiguredSize, Qt::red);

        QVERIFY(initiallyConfiguredStates & Test::XdgToplevel::State::Fullscreen);
        QCOMPARE(initiallyConfiguredSize, QSize(1280, 1024));
        QCOMPARE(window->frameGeometry(), RectF(0, 0, 1280, 1024));

        handles.emplace_back(WindowHandle{
            .window = window,
            .surface = std::move(surface),
            .shellSurface = std::move(shellSurface),
        });
    }
}

void TestPlacement::testPlaceCentered()
{
    // This test verifies that Centered placement policy works.

    KConfigGroup group = kwinApp()->config()->group(QStringLiteral("Windows"));
    group.writeEntry("Placement", Placement::policyToString(PlacementCentered));
    group.sync();
    workspace()->slotReconfigure();

    std::unique_ptr<KWayland::Client::Surface> surface(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface(Test::createXdgToplevelSurface(surface.get()));
    Window *window = Test::renderAndWaitForShown(surface.get(), QSize(100, 50), Qt::red);
    QVERIFY(window);
    QCOMPARE(window->frameGeometry(), RectF(590, 487, 100, 50));

    shellSurface.reset();
    QVERIFY(Test::waitForWindowClosed(window));
}

void TestPlacement::testPlaceUnderMouse()
{
    // This test verifies that Under Mouse placement policy works.

    KConfigGroup group = kwinApp()->config()->group(QStringLiteral("Windows"));
    group.writeEntry("Placement", Placement::policyToString(PlacementUnderMouse));
    group.sync();
    workspace()->slotReconfigure();

    KWin::input()->pointer()->warp(QPoint(200, 300));
    QCOMPARE(KWin::Cursors::self()->mouse()->pos(), QPoint(200, 300));

    std::unique_ptr<KWayland::Client::Surface> surface(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface(Test::createXdgToplevelSurface(surface.get()));
    Window *window = Test::renderAndWaitForShown(surface.get(), QSize(100, 50), Qt::red);
    QVERIFY(window);
    QCOMPARE(window->frameGeometry(), RectF(150, 275, 100, 50));

    shellSurface.reset();
    QVERIFY(Test::waitForWindowClosed(window));
}

void TestPlacement::testPlaceZeroCornered()
{
    // This test verifies that the Zero-Cornered placement policy works.

    KConfigGroup group = kwinApp()->config()->group(QStringLiteral("Windows"));
    group.writeEntry("Placement", Placement::policyToString(PlacementZeroCornered));
    group.sync();
    workspace()->slotReconfigure();

    std::unique_ptr<KWayland::Client::Surface> surface1(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface1(Test::createXdgToplevelSurface(surface1.get()));
    Window *window1 = Test::renderAndWaitForShown(surface1.get(), QSize(100, 50), Qt::red);
    QVERIFY(window1);
    QCOMPARE(window1->pos(), QPoint(0, 0));
    QCOMPARE(window1->size(), QSize(100, 50));

    std::unique_ptr<KWayland::Client::Surface> surface2(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface2(Test::createXdgToplevelSurface(surface2.get()));
    Window *window2 = Test::renderAndWaitForShown(surface2.get(), QSize(100, 50), Qt::blue);
    QVERIFY(window2);
    QCOMPARE(window2->pos(), window1->pos() + workspace()->cascadeOffset(workspace()->clientArea(PlacementArea, window2)));
    QCOMPARE(window2->size(), QSize(100, 50));

    std::unique_ptr<KWayland::Client::Surface> surface3(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface3(Test::createXdgToplevelSurface(surface3.get()));
    Window *window3 = Test::renderAndWaitForShown(surface3.get(), QSize(100, 50), Qt::green);
    QVERIFY(window3);
    QCOMPARE(window3->pos(), window2->pos() + workspace()->cascadeOffset(workspace()->clientArea(PlacementArea, window3)));
    QCOMPARE(window3->size(), QSize(100, 50));

    shellSurface3.reset();
    QVERIFY(Test::waitForWindowClosed(window3));
    shellSurface2.reset();
    QVERIFY(Test::waitForWindowClosed(window2));
    shellSurface1.reset();
    QVERIFY(Test::waitForWindowClosed(window1));
}

void TestPlacement::testPlaceRandom()
{
    // This test verifies that Random placement policy works.

    KConfigGroup group = kwinApp()->config()->group(QStringLiteral("Windows"));
    group.writeEntry("Placement", Placement::policyToString(PlacementRandom));
    group.sync();
    workspace()->slotReconfigure();

    std::unique_ptr<KWayland::Client::Surface> surface1(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface1(Test::createXdgToplevelSurface(surface1.get()));
    Window *window1 = Test::renderAndWaitForShown(surface1.get(), QSize(100, 50), Qt::red);
    QVERIFY(window1);
    QCOMPARE(window1->size(), QSize(100, 50));

    std::unique_ptr<KWayland::Client::Surface> surface2(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface2(Test::createXdgToplevelSurface(surface2.get()));
    Window *window2 = Test::renderAndWaitForShown(surface2.get(), QSize(100, 50), Qt::blue);
    QVERIFY(window2);
    QVERIFY(window2->pos() != window1->pos());
    QCOMPARE(window2->size(), QSize(100, 50));

    std::unique_ptr<KWayland::Client::Surface> surface3(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface3(Test::createXdgToplevelSurface(surface3.get()));
    Window *window3 = Test::renderAndWaitForShown(surface3.get(), QSize(100, 50), Qt::green);
    QVERIFY(window3);
    QVERIFY(window3->pos() != window1->pos());
    QVERIFY(window3->pos() != window2->pos());
    QCOMPARE(window3->size(), QSize(100, 50));

    shellSurface3.reset();
    QVERIFY(Test::waitForWindowClosed(window3));
    shellSurface2.reset();
    QVERIFY(Test::waitForWindowClosed(window2));
    shellSurface1.reset();
    QVERIFY(Test::waitForWindowClosed(window1));
}

void TestPlacement::testFullscreen()
{
    const QList<LogicalOutput *> outputs = workspace()->outputs();

    setPlacementPolicy(PlacementSmart);
    std::unique_ptr<KWayland::Client::Surface> surface(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface(Test::createXdgToplevelSurface(surface.get()));

    Window *window = Test::renderAndWaitForShown(surface.get(), QSize(100, 50), Qt::red);
    QVERIFY(window);
    window->sendToOutput(outputs[0]);

    // Wait for the configure event with the activated state.
    QSignalSpy toplevelConfigureRequestedSpy(shellSurface.get(), &Test::XdgToplevel::configureRequested);
    QSignalSpy surfaceConfigureRequestedSpy(shellSurface->xdgSurface(), &Test::XdgSurface::configureRequested);
    QVERIFY(surfaceConfigureRequestedSpy.wait());

    window->setFullScreen(true);

    QSignalSpy geometryChangedSpy(window, &Window::frameGeometryChanged);
    QVERIFY(surfaceConfigureRequestedSpy.wait());
    shellSurface->xdgSurface()->ack_configure(surfaceConfigureRequestedSpy.last().at(0).value<quint32>());
    Test::render(surface.get(), toplevelConfigureRequestedSpy.last().at(0).toSize(), Qt::red);
    QVERIFY(geometryChangedSpy.wait());
    QCOMPARE(window->frameGeometry(), RectF(outputs[0]->geometry()));

    // this doesn't require a round trip, so should be immediate
    window->sendToOutput(outputs[1]);
    QCOMPARE(window->frameGeometry(), RectF(outputs[1]->geometry()));
    QCOMPARE(geometryChangedSpy.count(), 2);
}

void TestPlacement::testCascadeIfCovering()
{
    // This test verifies that the cascade-if-covering adjustment works for the Centered placement
    // policy.

    KConfigGroup group = kwinApp()->config()->group(QStringLiteral("Windows"));
    group.writeEntry("Placement", Placement::policyToString(PlacementCentered));
    group.sync();
    workspace()->slotReconfigure();

    // window should be in center
    std::unique_ptr<KWayland::Client::Surface> surface1(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface1(Test::createXdgToplevelSurface(surface1.get()));
    Window *window1 = Test::renderAndWaitForShown(surface1.get(), QSize(100, 50), Qt::red);
    QVERIFY(window1);
    QCOMPARE(window1->pos(), QPoint(590, 487));
    QCOMPARE(window1->size(), QSize(100, 50));

    // window should be cascaded to avoid overlapping window 1
    std::unique_ptr<KWayland::Client::Surface> surface2(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface2(Test::createXdgToplevelSurface(surface2.get()));
    Window *window2 = Test::renderAndWaitForShown(surface2.get(), QSize(100, 50), Qt::blue);
    QVERIFY(window2);
    QCOMPARE(window2->pos(), window1->pos() + workspace()->cascadeOffset(workspace()->clientArea(PlacementArea, window2)));
    QCOMPARE(window2->size(), QSize(100, 50));

    // window should be cascaded to avoid overlapping window 1 and 2
    std::unique_ptr<KWayland::Client::Surface> surface3(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface3(Test::createXdgToplevelSurface(surface3.get()));
    Window *window3 = Test::renderAndWaitForShown(surface3.get(), QSize(100, 50), Qt::green);
    QVERIFY(window3);
    QCOMPARE(window3->pos(), window2->pos() + workspace()->cascadeOffset(workspace()->clientArea(PlacementArea, window3)));
    QCOMPARE(window3->size(), QSize(100, 50));

    shellSurface3.reset();
    QVERIFY(Test::waitForWindowClosed(window3));
    shellSurface2.reset();
    QVERIFY(Test::waitForWindowClosed(window2));
    shellSurface1.reset();
    QVERIFY(Test::waitForWindowClosed(window1));
}

void TestPlacement::testCascadeIfCoveringIgnoreNonCovering()
{
    // This test verifies that the cascade-if-covering adjustment doesn't take effect when the
    // other window wouldn't be fully covered.

    KConfigGroup group = kwinApp()->config()->group(QStringLiteral("Windows"));
    group.writeEntry("Placement", Placement::policyToString(PlacementCentered));
    group.sync();
    workspace()->slotReconfigure();

    std::unique_ptr<KWayland::Client::Surface> surface1(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface1(Test::createXdgToplevelSurface(surface1.get()));
    Window *window1 = Test::renderAndWaitForShown(surface1.get(), QSize(100, 50), Qt::red);
    QVERIFY(window1);

    // window should not be cascaded since it wouldn't fully overlap
    std::unique_ptr<KWayland::Client::Surface> surface2(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface2(Test::createXdgToplevelSurface(surface2.get()));
    Window *window2 = Test::renderAndWaitForShown(surface2.get(), QSize(50, 50), Qt::blue);
    QVERIFY(window2);
    QCOMPARE(window2->pos(), QPoint(615, 487));
    QCOMPARE(window2->size(), QSize(50, 50));

    shellSurface2.reset();
    QVERIFY(Test::waitForWindowClosed(window2));
    shellSurface1.reset();
    QVERIFY(Test::waitForWindowClosed(window1));
}

void TestPlacement::testCascadeIfCoveringIgnoreOutOfArea()
{
    // This test verifies that the cascade-if-covering adjustment doesn't take effect when there is
    // not enough space on the placement area to cascade.

    KConfigGroup group = kwinApp()->config()->group(QStringLiteral("Windows"));
    group.writeEntry("Placement", Placement::policyToString(PlacementCentered));
    group.sync();
    workspace()->slotReconfigure();

    std::unique_ptr<KWayland::Client::Surface> surface1(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface1(Test::createXdgToplevelSurface(surface1.get()));
    Window *window1 = Test::renderAndWaitForShown(surface1.get(), QSize(100, 50), Qt::red);
    QVERIFY(window1);

    // window should not be cascaded since it would be out of bounds of work area
    std::unique_ptr<KWayland::Client::Surface> surface2(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface2(Test::createXdgToplevelSurface(surface2.get()));
    Window *window2 = Test::renderAndWaitForShown(surface2.get(), QSize(1280, 1024), Qt::blue);
    QVERIFY(window2);
    QCOMPARE(window2->pos(), QPoint(0, 0));
    QCOMPARE(window2->size(), QSize(1280, 1024));

    shellSurface2.reset();
    QVERIFY(Test::waitForWindowClosed(window2));
    shellSurface1.reset();
    QVERIFY(Test::waitForWindowClosed(window1));
}

void TestPlacement::testCascadeIfCoveringIgnoreAlreadyCovered()
{
    // This test verifies that the cascade-if-covering adjustment doesn't take effect when the
    // other window is already fully covered by other windows anyway.

    KConfigGroup group = kwinApp()->config()->group(QStringLiteral("Windows"));
    group.writeEntry("Placement", Placement::policyToString(PlacementCentered));
    group.sync();
    workspace()->slotReconfigure();

    std::unique_ptr<KWayland::Client::Surface> surface1(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface1(Test::createXdgToplevelSurface(surface1.get()));
    Window *window1 = Test::renderAndWaitForShown(surface1.get(), QSize(100, 50), Qt::red);
    QVERIFY(window1);

    std::unique_ptr<KWayland::Client::Surface> surface2(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface2(Test::createXdgToplevelSurface(surface2.get()));
    Window *window2 = Test::renderAndWaitForShown(surface2.get(), QSize(1280, 1024), Qt::blue);
    QVERIFY(window2);

    // window should not be cascaded since the small window is already fully covered by the
    // large window anyway
    std::unique_ptr<KWayland::Client::Surface> surface3(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface3(Test::createXdgToplevelSurface(surface3.get()));
    Window *window3 = Test::renderAndWaitForShown(surface3.get(), QSize(100, 50), Qt::green);
    QVERIFY(window3);
    QCOMPARE(window3->pos(), QPoint(590, 487));
    QCOMPARE(window3->size(), QSize(100, 50));

    shellSurface3.reset();
    QVERIFY(Test::waitForWindowClosed(window3));
    shellSurface2.reset();
    QVERIFY(Test::waitForWindowClosed(window2));
    shellSurface1.reset();
    QVERIFY(Test::waitForWindowClosed(window1));
}

void TestPlacement::testTitlebarOnScreen_data()
{
    QTest::addColumn<PlacementPolicy>("placementMode");
    QTest::addRow("PlacementRandom") << PlacementPolicy::PlacementRandom;
    QTest::addRow("PlacementSmart") << PlacementPolicy::PlacementSmart;
    QTest::addRow("PlacementCentered") << PlacementPolicy::PlacementCentered;
    QTest::addRow("PlacementZeroCornered") << PlacementPolicy::PlacementZeroCornered;
    QTest::addRow("PlacementUnderMouse") << PlacementPolicy::PlacementUnderMouse;
    QTest::addRow("PlacementMaximizing") << PlacementPolicy::PlacementMaximizing;
}

void TestPlacement::testTitlebarOnScreen()
{
    // this test verifies that windows that are bigger than the screen
    // still get placed with their title bar on the screen

    QFETCH(PlacementPolicy, placementMode);
    setPlacementPolicy(PlacementPolicy(placementMode));

    KWin::input()->pointer()->warp(QPoint(200, 0));
    QCOMPARE(KWin::Cursors::self()->mouse()->pos(), QPoint(200, 0));

    std::unique_ptr<KWayland::Client::Surface> surface(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface(Test::createXdgToplevelSurface(surface.get()));
    Window *window = Test::renderAndWaitForShown(surface.get(), QSize(100, workspace()->outputs().front()->geometry().height() + 100), Qt::red);
    QVERIFY(window);
    QCOMPARE(window->frameGeometry().y(), 0);

    shellSurface.reset();
    QVERIFY(Test::waitForWindowClosed(window));
}

void TestPlacement::testPlacementTrackerRestoreSurvivesReentrantRemoval()
{
    setPlacementPolicy(PlacementSmart);
    const auto backendOutputs = kwinApp()->outputBackend()->outputs();
    QCOMPARE(backendOutputs.size(), 2);
    const auto restoreOutputs = qScopeGuard([backendOutputs]() {
        OutputConfiguration config;
        config.changeSet(backendOutputs[1])->enabled = true;
        workspace()->applyOutputConfiguration(config);
    });

    std::unique_ptr<KWayland::Client::Surface> surface1(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface1(Test::createXdgToplevelSurface(surface1.get()));
    Window *w1 = Test::renderAndWaitForShown(surface1.get(), QSize(300, 220), Qt::red);
    QVERIFY(w1);

    std::unique_ptr<KWayland::Client::Surface> surface2(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface2(Test::createXdgToplevelSurface(surface2.get()));
    Window *w2 = Test::renderAndWaitForShown(surface2.get(), QSize(300, 220), Qt::blue);
    QVERIFY(w2);

    w1->move(QPointF(50, 60));
    w2->move(QPointF(1350, 60));
    QCOMPARE(w1->frameGeometry().topLeft(), QPointF(50, 60));
    QCOMPARE(w2->frameGeometry().topLeft(), QPointF(1350, 60));

    // Disable output 1 while keeping output UUIDs stable so PlacementTracker saves/restores the exact layout key.
    {
        OutputConfiguration config;
        config.changeSet(backendOutputs[1])->enabled = false;
        QVERIFY(workspace()->applyOutputConfiguration(config));
    }
    w1->move(QPointF(160, 180));

    // When re-enabling output 1, destroy w1 and w2 reentrantly inside w1's frameGeometryChanged.
    // PlacementTracker::restore() must snapshot m_savedWindows, hold ref()/unref(), and not crash or UAF.
    QPointer<Window> guard1(w1);
    QPointer<Window> guard2(w2);
    bool callbackRan = false;
    const auto conn = connect(w1, &Window::frameGeometryChanged, w1, [&]() {
        callbackRan = true;
        if (guard2) {
            guard2->destroyWindow();
        }
        if (guard1) {
            guard1->destroyWindow();
        }
    }, Qt::SingleShotConnection);

    {
        OutputConfiguration config;
        config.changeSet(backendOutputs[1])->enabled = true;
        QVERIFY(workspace()->applyOutputConfiguration(config));
    }
    disconnect(conn);
    QVERIFY(callbackRan);
    QVERIFY(!guard1 || guard1->isDeleted());
    QVERIFY(!guard2 || guard2->isDeleted());

    shellSurface2.reset();
    surface2.reset();
    shellSurface1.reset();
    surface1.reset();
    QVERIFY(Test::waylandSync());
}

void TestPlacement::testPlacementTrackerIgnoresAutomaticWorkspaceLayout()
{
    setPlacementPolicy(PlacementSmart);
    const auto backendOutputs = kwinApp()->outputBackend()->outputs();
    QCOMPARE(backendOutputs.size(), 2);
    const auto restoreOutputs = qScopeGuard([backendOutputs]() {
        OutputConfiguration config;
        config.changeSet(backendOutputs[1])->enabled = true;
        workspace()->applyOutputConfiguration(config);
    });

    std::unique_ptr<KWayland::Client::Surface> surface(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> shellSurface(Test::createXdgToplevelSurface(surface.get()));
    QSignalSpy configured(shellSurface->xdgSurface(), &Test::XdgSurface::configureRequested);
    Window *window = Test::renderAndWaitForShown(surface.get(), QSize(300, 220), Qt::blue);
    QVERIFY(window);
    if (!configured.isEmpty() || configured.wait(200)) {
        shellSurface->xdgSurface()->ack_configure(configured.last().at(0).toUInt());
        Test::render(surface.get(), QSize(300, 220), Qt::blue);
        QVERIFY(Test::waylandSync());
    }
    window->move(QPointF(100, 120));
    const RectF floating = window->frameGeometry();
    QCOMPARE(floating, RectF(100, 120, 300, 220));

    auto *writer = workspace()->placementWriter();
    auto *controller = workspace()->transientTileController();
    QVERIFY(writer && controller);
    QObject provider;
    const QUuid token = writer->registerProvider(&provider);
    QVERIFY(!token.isNull());

    auto *output = window->moveResizeOutput();
    auto *desktop = VirtualDesktopManager::self()->currentDesktop(output);
    const RectF layoutCell(0, 0, 640, 500);
    configured.clear();
    QCOMPARE(controller->applyWorkspaceLayout(output, desktop, {{window->internalId(), layoutCell}}, false, token),
             TransientTileController::Result::Accepted);
    QTRY_VERIFY(!configured.isEmpty());
    shellSurface->xdgSurface()->ack_configure(configured.last().at(0).toUInt());
    Test::render(surface.get(), QSize(640, 500), Qt::blue);
    QVERIFY(Test::waylandSync());
    QCOMPARE(window->frameGeometry(), layoutCell);

    // Switching output configuration (disable output 1, then re-enable it) must restore the user's
    // saved floating geometry, not the automatic workspace-layout cell.
    configured.clear();
    {
        OutputConfiguration config;
        config.changeSet(backendOutputs[1])->enabled = false;
        QVERIFY(workspace()->applyOutputConfiguration(config));
    }
    {
        OutputConfiguration config;
        config.changeSet(backendOutputs[1])->enabled = true;
        QVERIFY(workspace()->applyOutputConfiguration(config));
    }
    QCOMPARE(window->moveResizeGeometry(), floating);
    QTRY_VERIFY(!configured.isEmpty());
    shellSurface->xdgSurface()->ack_configure(configured.last().at(0).toUInt());
    Test::render(surface.get(), floating.size().toSize(), Qt::blue);
    QVERIFY(Test::waylandSync());
    QCOMPARE(window->frameGeometry(), floating);

    // The first visit to the single-output layout only saw an automatic cell.
    // Returning while floating must not bring that cell back.
    OutputConfiguration disable;
    disable.changeSet(backendOutputs[1])->enabled = false;
    QVERIFY(workspace()->applyOutputConfiguration(disable));
    QCOMPARE(window->moveResizeGeometry(), floating);

    shellSurface.reset();
    QVERIFY(Test::waitForWindowClosed(window));
}

WAYLANDTEST_MAIN(TestPlacement)
#include "placement_test.moc"
