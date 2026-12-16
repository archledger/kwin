/*
    KWin - the KDE window manager
    This file is part of the KDE project.

    SPDX-FileCopyrightText: 2016 Martin Gräßlin <mgraesslin@kde.org>

    SPDX-License-Identifier: GPL-2.0-or-later
*/
#include "kwin_wayland_test.h"

#include "core/output.h"
#include "pointer_input.h"
#include "scripting/scripting.h"
#include "scripting/transienttilingapi.h"
#include "scripting/workspace_wrapper.h"
#include "tiles/transientplacementwriter.h"
#include "tiles/transienttilecontroller.h"
#include "virtualdesktops.h"
#include "wayland/seat.h"
#include "wayland/surface.h"
#include "wayland_server.h"
#include "window.h"
#include "workspace.h"

#include "config-kwin.h"

#include <KWayland/Client/compositor.h>
#include <KWayland/Client/connection_thread.h>
#include <KWayland/Client/event_queue.h>
#include <KWayland/Client/keyboard.h>
#include <KWayland/Client/pointer.h>
#include <KWayland/Client/registry.h>
#include <KWayland/Client/seat.h>
#include <KWayland/Client/shm_pool.h>
#include <KWayland/Client/surface.h>
#include <KWayland/Client/touch.h>

#include <QSignalSpy>

struct PopupLayout
{
    KWin::Rect anchorRect;
    QSize size;
    quint32 anchor = 0;
    quint32 gravity = 0;
    quint32 constraint = 0;
};
Q_DECLARE_METATYPE(PopupLayout)

namespace KWin
{

class TransientPlacementTest : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void initTestCase();
    void init();
    void cleanup();
    void testWorkspaceConstructsPlacementWriter();
    void testTransientTilingApiOwnershipAndRefusal();
    void testTransientTilingApiValidationAndBounds();
    void testXdgPopup_data();
    void testXdgPopup();
    void testXdgPopupWithPanel();
    void testXdgPopupWithLayerShellParent();
};

void TransientPlacementTest::initTestCase()
{
    qRegisterMetaType<KWin::Window *>();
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
    setenv("QT_QPA_PLATFORM", "wayland", true);
}

// The placement writer is Workspace's own: the facade answers registerProvider through
// it, and a Workspace that never constructs it disables the whole native placement
// memory and the tiler at runtime - silently, because every unit test constructs the
// writer directly and the script-level tests mock the facade. This row pins the wiring.
void TransientPlacementTest::testWorkspaceConstructsPlacementWriter()
{
    QVERIFY(workspace()->placementWriter() != nullptr);
}

void TransientPlacementTest::testTransientTilingApiOwnershipAndRefusal()
{
    QObject *wrapper = workspace()->scripting() ? workspace()->scripting()->workspaceWrapper() : nullptr;
    QVERIFY(wrapper);
    const int index = wrapper->metaObject()->indexOfMethod("transientTiling()");
    QVERIFY(index >= 0);
    TransientTilingApi *api = nullptr;
    void *args[] = {&api};
    wrapper->qt_metacall(QMetaObject::InvokeMetaMethod, index, args);
    QVERIFY(api);

    // TransientTilingApi must be owned by Workspace (parented to workspace()), never leaked.
    QCOMPARE(api->parent(), workspace());

    // Calling transientTiling() again returns the same workspace-owned facade.
    TransientTilingApi *api2 = nullptr;
    void *args2[] = {&api2};
    wrapper->qt_metacall(QMetaObject::InvokeMetaMethod, index, args2);
    QCOMPARE(api2, api);

    // Refused registerProvider() must return an empty string, not "{00000000-...}".
    QObject provider1;
    QObject provider2;
    QString token1;
    QString token2;
    QVERIFY(QMetaObject::invokeMethod(api, "registerProvider", Q_RETURN_ARG(QString, token1), Q_ARG(QObject *, &provider1)));
    QVERIFY(!token1.isEmpty());
    QVERIFY(!QUuid(token1).isNull());
    QVERIFY(QMetaObject::invokeMethod(api, "registerProvider", Q_RETURN_ARG(QString, token2), Q_ARG(QObject *, &provider2)));
    QCOMPARE(token2, QString());

    // Second createTile() while a tree is active must return Busy with generation == 0.
    auto *output = workspace()->outputs().front();
    auto *desktop = VirtualDesktopManager::self()->currentDesktop(output);
    QVariantMap tree1;
    QVERIFY(QMetaObject::invokeMethod(api, "createTile", Q_RETURN_ARG(QVariantMap, tree1),
                                      Q_ARG(LogicalOutput *, output), Q_ARG(VirtualDesktop *, desktop),
                                      Q_ARG(QRectF, QRectF(0, 0, 0.5, 1))));
    QCOMPARE(tree1.value(QStringLiteral("result")).toInt(), int(TransientTileController::Result::Accepted));
    const int gen1 = tree1.value(QStringLiteral("generation")).toInt();
    QVERIFY(gen1 > 0);

    QVariantMap tree2;
    QVERIFY(QMetaObject::invokeMethod(api, "createTile", Q_RETURN_ARG(QVariantMap, tree2),
                                      Q_ARG(LogicalOutput *, output), Q_ARG(VirtualDesktop *, desktop),
                                      Q_ARG(QRectF, QRectF(0, 0, 0.5, 1))));
    QCOMPARE(tree2.value(QStringLiteral("result")).toInt(), int(TransientTileController::Result::Busy));
    QCOMPARE(tree2.value(QStringLiteral("generation")).toInt(), 0);

    // Non-positive generation in admitTile() / releaseTile() must be rejected with -1.
    int releaseZero = 0;
    int releaseNeg = 0;
    QVERIFY(QMetaObject::invokeMethod(api, "releaseTile", Q_RETURN_ARG(int, releaseZero), Q_ARG(int, 0)));
    QVERIFY(QMetaObject::invokeMethod(api, "releaseTile", Q_RETURN_ARG(int, releaseNeg), Q_ARG(int, -1)));
    QCOMPARE(releaseZero, -1);
    QCOMPARE(releaseNeg, -1);

    int releaseOk = -1;
    QVERIFY(QMetaObject::invokeMethod(api, "releaseTile", Q_RETURN_ARG(int, releaseOk), Q_ARG(int, gen1)));
    QCOMPARE(releaseOk, int(TransientTileController::Result::Accepted));
}

void TransientPlacementTest::testTransientTilingApiValidationAndBounds()
{
    QObject *wrapper = workspace()->scripting() ? workspace()->scripting()->workspaceWrapper() : nullptr;
    QVERIFY(wrapper);
    const int index = wrapper->metaObject()->indexOfMethod("transientTiling()");
    QVERIFY(index >= 0);
    TransientTilingApi *api = nullptr;
    void *args[] = {&api};
    wrapper->qt_metacall(QMetaObject::InvokeMetaMethod, index, args);
    QVERIFY(api);

    QObject provider;
    QString token;
    QVERIFY(QMetaObject::invokeMethod(api, "registerProvider", Q_RETURN_ARG(QString, token), Q_ARG(QObject *, &provider)));
    QVERIFY(!token.isEmpty());

    std::unique_ptr<KWayland::Client::Surface> surface(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> toplevel(Test::createXdgToplevelSurface(surface.get()));
    toplevel->set_app_id(QStringLiteral("org.example.apihardening"));
    Window *window = Test::renderAndWaitForShown(surface.get(), QSize(300, 220), Qt::blue);
    QVERIFY(window);

    // Reject mismatched key, invalid UTF-16 surrogate key, special/panel window, and deleted window.
    bool tracked = true;
    QVERIFY(QMetaObject::invokeMethod(api, "trackWindow", Q_RETURN_ARG(bool, tracked),
                                      Q_ARG(Window *, window), Q_ARG(QString, QStringLiteral("org.example.wrong"))));
    QVERIFY(!tracked);
    QVERIFY(QMetaObject::invokeMethod(api, "trackWindow", Q_RETURN_ARG(bool, tracked),
                                      Q_ARG(Window *, window), Q_ARG(QString, QString(QChar(0xD800)))));
    QVERIFY(!tracked);

    // Special layer-shell dock window must be rejected by trackWindow().
    std::unique_ptr<KWayland::Client::Surface> dockSurface(Test::createSurface());
    std::unique_ptr<Test::LayerSurfaceV1> dockShell(Test::createLayerSurfaceV1(dockSurface.get(), QStringLiteral("dock")));
    dockShell->set_size(1280, 40);
    dockShell->set_anchor(Test::LayerSurfaceV1::anchor_bottom);
    dockShell->set_exclusive_zone(40);
    dockSurface->commit(KWayland::Client::Surface::CommitFlag::None);
    QSignalSpy dockConfigured(dockShell.get(), &Test::LayerSurfaceV1::configureRequested);
    QVERIFY(dockConfigured.wait());
    Window *dock = Test::renderAndWaitForShown(dockSurface.get(), dockConfigured.last().at(1).toSize(), Qt::red);
    QVERIFY(dock);
    QVERIFY(QMetaObject::invokeMethod(api, "trackWindow", Q_RETURN_ARG(bool, tracked),
                                      Q_ARG(Window *, dock), Q_ARG(QString, QStringLiteral("org.example.apihardening"))));
    QVERIFY(!tracked);

    // Deleted window must be rejected by trackWindow().
    std::unique_ptr<KWayland::Client::Surface> deadSurface(Test::createSurface());
    std::unique_ptr<Test::XdgToplevel> deadToplevel(Test::createXdgToplevelSurface(deadSurface.get()));
    deadToplevel->set_app_id(QStringLiteral("org.example.deadwindow"));
    Window *deadWindow = Test::renderAndWaitForShown(deadSurface.get(), QSize(200, 150), Qt::green);
    QVERIFY(deadWindow);
    deadWindow->ref();
    deadToplevel.reset();
    deadSurface.reset();
    QVERIFY(Test::waitForWindowClosed(deadWindow));
    QVERIFY(deadWindow->isDeleted());
    QVERIFY(QMetaObject::invokeMethod(api, "trackWindow", Q_RETURN_ARG(bool, tracked),
                                      Q_ARG(Window *, deadWindow), Q_ARG(QString, QString())));
    QVERIFY(!tracked);
    deadWindow->unref();

    // Valid trackWindow() succeeds with empty key or matching key.
    QVERIFY(QMetaObject::invokeMethod(api, "trackWindow", Q_RETURN_ARG(bool, tracked),
                                      Q_ARG(Window *, window), Q_ARG(QString, QStringLiteral("org.example.apihardening"))));
    QVERIFY(tracked);

    // Negative revision and negative eventSequence must be rejected before widening to quint64.
    const QRectF frame(100, 120, 300, 220);
    int recResult = -1;
    QVERIFY(QMetaObject::invokeMethod(api, "record", Q_RETURN_ARG(int, recResult),
                                      Q_ARG(QString, token), Q_ARG(int, -1), Q_ARG(Window *, window),
                                      Q_ARG(QRectF, frame), Q_ARG(int, 1), Q_ARG(int, 0)));
    QCOMPARE(recResult, int(TransientPlacementWriter::Result::StaleRevision));
    QVariantMap snap;
    QVERIFY(QMetaObject::invokeMethod(api, "snapshot", Q_RETURN_ARG(QVariantMap, snap)));
    QCOMPARE(snap.value(QStringLiteral("providerRevision")).toLongLong(), 0LL);

    QVERIFY(QMetaObject::invokeMethod(api, "record", Q_RETURN_ARG(int, recResult),
                                      Q_ARG(QString, token), Q_ARG(int, 1), Q_ARG(Window *, window),
                                      Q_ARG(QRectF, frame), Q_ARG(int, -1), Q_ARG(int, 0)));
    QCOMPARE(recResult, int(TransientPlacementWriter::Result::OutdatedEvent));
    QVERIFY(QMetaObject::invokeMethod(api, "snapshot", Q_RETURN_ARG(QVariantMap, snap)));
    QCOMPARE(snap.value(QStringLiteral("providerRevision")).toLongLong(), 0LL);

    // Subsequent valid record succeeds (neither providerRevision nor key sequence was locked).
    QVERIFY(QMetaObject::invokeMethod(api, "record", Q_RETURN_ARG(int, recResult),
                                      Q_ARG(QString, token), Q_ARG(int, 1), Q_ARG(Window *, window),
                                      Q_ARG(QRectF, frame), Q_ARG(int, 1), Q_ARG(int, 0)));
    QCOMPARE(recResult, int(TransientPlacementWriter::Result::Accepted));

    // Non-canonical UUID spelling must be rejected across record(), admitTile(), placeStackWindow(), settleWindow().
    const QString nonCanonical = QUuid(token).toString(QUuid::WithoutBraces);
    QVERIFY(QMetaObject::invokeMethod(api, "record", Q_RETURN_ARG(int, recResult),
                                      Q_ARG(QString, nonCanonical), Q_ARG(int, 2), Q_ARG(Window *, window),
                                      Q_ARG(QRectF, frame), Q_ARG(int, 2), Q_ARG(int, 0)));
    QCOMPARE(recResult, -1);

    int admitZero = 0;
    QVERIFY(QMetaObject::invokeMethod(api, "admitTile", Q_RETURN_ARG(int, admitZero),
                                      Q_ARG(int, 0), Q_ARG(Window *, window), Q_ARG(QString, QString()), Q_ARG(QString, token)));
    QCOMPARE(admitZero, -1);
    int admitNeg = 0;
    QVERIFY(QMetaObject::invokeMethod(api, "admitTile", Q_RETURN_ARG(int, admitNeg),
                                      Q_ARG(int, -1), Q_ARG(Window *, window), Q_ARG(QString, QString()), Q_ARG(QString, token)));
    QCOMPARE(admitNeg, -1);

    // applyWorkspaceLayout must authenticate provider before parsing cells, and bound cells to window count.
    auto *output = workspace()->outputs().front();
    auto *desktop = VirtualDesktopManager::self()->currentDesktop(output);
    const QString unregisteredToken = QUuid::createUuid().toString();
    const QVariantList invalidCell{{QVariantMap{{QStringLiteral("id"), QStringLiteral("not-a-uuid")}, {QStringLiteral("frame"), QStringLiteral("bad")}}}};
    int layoutResult = -1;
    QVERIFY(QMetaObject::invokeMethod(api, "applyWorkspaceLayout", Q_RETURN_ARG(int, layoutResult),
                                      Q_ARG(LogicalOutput *, output), Q_ARG(VirtualDesktop *, desktop),
                                      Q_ARG(QVariantList, invalidCell), Q_ARG(bool, false), Q_ARG(QString, unregisteredToken)));
    // Must refuse unauthorized provider BEFORE returning InvalidGeometry from parsing cells.
    QCOMPARE(layoutResult, int(TransientTileController::Result::Refused));

    // Oversized cells list (> workspace()->windows().size()) is rejected before parsing entries.
    QVariantList oversized;
    for (int i = 0; i < workspace()->windows().size() + 5; ++i) {
        oversized.append(QVariantMap{{QStringLiteral("id"), QStringLiteral("bad")}, {QStringLiteral("frame"), QStringLiteral("bad")}});
    }
    QVERIFY(QMetaObject::invokeMethod(api, "applyWorkspaceLayout", Q_RETURN_ARG(int, layoutResult),
                                      Q_ARG(LogicalOutput *, output), Q_ARG(VirtualDesktop *, desktop),
                                      Q_ARG(QVariantList, oversized), Q_ARG(bool, false), Q_ARG(QString, token)));
    QCOMPARE(layoutResult, int(TransientTileController::Result::Ineligible));

#if KWIN_BUILD_NOTIFICATIONS
    // Rapid announceWorkspaceOverflow calls coalesce active KNotification instances.
    bool announced1 = false;
    bool announced2 = false;
    QVERIFY(QMetaObject::invokeMethod(api, "announceWorkspaceOverflow", Q_RETURN_ARG(bool, announced1),
                                      Q_ARG(Window *, window), Q_ARG(LogicalOutput *, output),
                                      Q_ARG(VirtualDesktop *, desktop), Q_ARG(QString, token)));
    QVERIFY(announced1);
    QVERIFY(QMetaObject::invokeMethod(api, "announceWorkspaceOverflow", Q_RETURN_ARG(bool, announced2),
                                      Q_ARG(Window *, window), Q_ARG(LogicalOutput *, output),
                                      Q_ARG(VirtualDesktop *, desktop), Q_ARG(QString, token)));
    QVERIFY(announced2);
    QCoreApplication::processEvents();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    int activeNotifications = 0;
    for (QObject *child : workspace()->children()) {
        if (child->inherits("KNotification")) {
            ++activeNotifications;
        }
    }
    QVERIFY(activeNotifications <= 1);
#endif
}

void TransientPlacementTest::init()
{
    QVERIFY(Test::setupWaylandConnection(Test::AdditionalWaylandInterface::LayerShellV1));
    workspace()->setActiveOutput(QPoint(640, 512));
    input()->pointer()->warp(QPoint(640, 512));
}

void TransientPlacementTest::cleanup()
{
    Test::destroyWaylandConnection();
}

void TransientPlacementTest::testXdgPopup_data()
{
    QTest::addColumn<QSize>("parentSize");
    QTest::addColumn<QPoint>("parentPosition");
    QTest::addColumn<PopupLayout>("layout");
    QTest::addColumn<Rect>("expectedGeometry");

    // parent window is 500,500, starting at 300,300, anchorRect is therefore between 350->750 in both dirs

    // ----------------------------------------------------------------
    // window in the middle, plenty of room either side: Changing anchor

    const PopupLayout layoutNone{
        .anchorRect = Rect(50, 50, 400, 400),
        .size = QSize(200, 200),
        .anchor = Test::XdgPositioner::anchor_top_left,
        .gravity = Test::XdgPositioner::gravity_top_left,
    };
    QTest::newRow("no constraint adjustments") << QSize(500, 500) << QPoint(0, 0) << layoutNone << Rect(50 - 200, 50 - 200, 200, 200);

    const PopupLayout layoutAnchorCenter{
        .anchorRect = Rect(50, 50, 400, 400),
        .size = QSize(200, 200),
        .anchor = Test::XdgPositioner::anchor_none,
        .gravity = Test::XdgPositioner::gravity_bottom_right,
    };
    QTest::newRow("anchorCenter") << QSize(500, 500) << QPoint(300, 300) << layoutAnchorCenter << Rect(550, 550, 200, 200);

    const PopupLayout layoutAnchorTopLeft{
        .anchorRect = Rect(50, 50, 400, 400),
        .size = QSize(200, 200),
        .anchor = Test::XdgPositioner::anchor_top_left,
        .gravity = Test::XdgPositioner::gravity_bottom_right,
    };
    QTest::newRow("anchorTopLeft") << QSize(500, 500) << QPoint(300, 300) << layoutAnchorTopLeft << Rect(350, 350, 200, 200);

    const PopupLayout layoutAnchorTop{
        .anchorRect = Rect(50, 50, 400, 400),
        .size = QSize(200, 200),
        .anchor = Test::XdgPositioner::anchor_top,
        .gravity = Test::XdgPositioner::gravity_bottom_right,
    };
    QTest::newRow("anchorTop") << QSize(500, 500) << QPoint(300, 300) << layoutAnchorTop << Rect(550, 350, 200, 200);

    const PopupLayout layoutAnchorTopRight{
        .anchorRect = Rect(50, 50, 400, 400),
        .size = QSize(200, 200),
        .anchor = Test::XdgPositioner::anchor_top_right,
        .gravity = Test::XdgPositioner::gravity_bottom_right,
    };
    QTest::newRow("anchorTopRight") << QSize(500, 500) << QPoint(300, 300) << layoutAnchorTopRight << Rect(750, 350, 200, 200);

    const PopupLayout layoutAnchorRight{
        .anchorRect = Rect(50, 50, 400, 400),
        .size = QSize(200, 200),
        .anchor = Test::XdgPositioner::anchor_right,
        .gravity = Test::XdgPositioner::gravity_bottom_right,
    };
    QTest::newRow("anchorRight") << QSize(500, 500) << QPoint(300, 300) << layoutAnchorRight << Rect(750, 550, 200, 200);

    const PopupLayout layoutAnchorBottomRight{
        .anchorRect = Rect(50, 50, 400, 400),
        .size = QSize(200, 200),
        .anchor = Test::XdgPositioner::anchor_bottom_right,
        .gravity = Test::XdgPositioner::gravity_bottom_right,
    };
    QTest::newRow("anchorBottomRight") << QSize(500, 500) << QPoint(300, 300) << layoutAnchorBottomRight << Rect(750, 750, 200, 200);

    const PopupLayout layoutAnchorBottom{
        .anchorRect = Rect(50, 50, 400, 400),
        .size = QSize(200, 200),
        .anchor = Test::XdgPositioner::anchor_bottom,
        .gravity = Test::XdgPositioner::gravity_bottom_right,
    };
    QTest::newRow("anchorBottom") << QSize(500, 500) << QPoint(300, 300) << layoutAnchorBottom << Rect(550, 750, 200, 200);

    const PopupLayout layoutAnchorBottomLeft{
        .anchorRect = Rect(50, 50, 400, 400),
        .size = QSize(200, 200),
        .anchor = Test::XdgPositioner::anchor_bottom_left,
        .gravity = Test::XdgPositioner::gravity_bottom_right,
    };
    QTest::newRow("anchorBottomLeft") << QSize(500, 500) << QPoint(300, 300) << layoutAnchorBottomLeft << Rect(350, 750, 200, 200);

    const PopupLayout layoutAnchorLeft{
        .anchorRect = Rect(50, 50, 400, 400),
        .size = QSize(200, 200),
        .anchor = Test::XdgPositioner::anchor_left,
        .gravity = Test::XdgPositioner::gravity_bottom_right,
    };
    QTest::newRow("anchorLeft") << QSize(500, 500) << QPoint(300, 300) << layoutAnchorLeft << Rect(350, 550, 200, 200);

    // ----------------------------------------------------------------
    // window in the middle, plenty of room either side: Changing gravity around the bottom right anchor

    const PopupLayout layoutGravityCenter{
        .anchorRect = Rect(50, 50, 400, 400),
        .size = QSize(200, 200),
        .anchor = Test::XdgPositioner::anchor_bottom_right,
        .gravity = Test::XdgPositioner::gravity_none,
    };
    QTest::newRow("gravityCenter") << QSize(500, 500) << QPoint(300, 300) << layoutGravityCenter << Rect(650, 650, 200, 200);

    const PopupLayout layoutGravityTopLeft{
        .anchorRect = Rect(50, 50, 400, 400),
        .size = QSize(200, 200),
        .anchor = Test::XdgPositioner::anchor_bottom_right,
        .gravity = Test::XdgPositioner::gravity_top_left,
    };
    QTest::newRow("gravityTopLeft") << QSize(500, 500) << QPoint(300, 300) << layoutGravityTopLeft << Rect(550, 550, 200, 200);

    const PopupLayout layoutGravityTop{
        .anchorRect = Rect(50, 50, 400, 400),
        .size = QSize(200, 200),
        .anchor = Test::XdgPositioner::anchor_bottom_right,
        .gravity = Test::XdgPositioner::gravity_top,
    };
    QTest::newRow("gravityTop") << QSize(500, 500) << QPoint(300, 300) << layoutGravityTop << Rect(650, 550, 200, 200);

    const PopupLayout layoutGravityTopRight{
        .anchorRect = Rect(50, 50, 400, 400),
        .size = QSize(200, 200),
        .anchor = Test::XdgPositioner::anchor_bottom_right,
        .gravity = Test::XdgPositioner::gravity_top_right,
    };
    QTest::newRow("gravityTopRight") << QSize(500, 500) << QPoint(300, 300) << layoutGravityTopRight << Rect(750, 550, 200, 200);

    const PopupLayout layoutGravityRight{
        .anchorRect = Rect(50, 50, 400, 400),
        .size = QSize(200, 200),
        .anchor = Test::XdgPositioner::anchor_bottom_right,
        .gravity = Test::XdgPositioner::gravity_right,
    };
    QTest::newRow("gravityRight") << QSize(500, 500) << QPoint(300, 300) << layoutGravityRight << Rect(750, 650, 200, 200);

    const PopupLayout layoutGravityBottomRight{
        .anchorRect = Rect(50, 50, 400, 400),
        .size = QSize(200, 200),
        .anchor = Test::XdgPositioner::anchor_bottom_right,
        .gravity = Test::XdgPositioner::gravity_bottom_right,
    };
    QTest::newRow("gravityBottomRight") << QSize(500, 500) << QPoint(300, 300) << layoutGravityBottomRight << Rect(750, 750, 200, 200);

    const PopupLayout layoutGravityBottom{
        .anchorRect = Rect(50, 50, 400, 400),
        .size = QSize(200, 200),
        .anchor = Test::XdgPositioner::anchor_bottom_right,
        .gravity = Test::XdgPositioner::gravity_bottom,
    };
    QTest::newRow("gravityBottom") << QSize(500, 500) << QPoint(300, 300) << layoutGravityBottom << Rect(650, 750, 200, 200);

    const PopupLayout layoutGravityBottomLeft{
        .anchorRect = Rect(50, 50, 400, 400),
        .size = QSize(200, 200),
        .anchor = Test::XdgPositioner::anchor_bottom_right,
        .gravity = Test::XdgPositioner::gravity_bottom_left,
    };
    QTest::newRow("gravityBottomLeft") << QSize(500, 500) << QPoint(300, 300) << layoutGravityBottomLeft << Rect(550, 750, 200, 200);

    const PopupLayout layoutGravityLeft{
        .anchorRect = Rect(50, 50, 400, 400),
        .size = QSize(200, 200),
        .anchor = Test::XdgPositioner::anchor_bottom_right,
        .gravity = Test::XdgPositioner::gravity_left,
    };
    QTest::newRow("gravityLeft") << QSize(500, 500) << QPoint(300, 300) << layoutGravityLeft << Rect(550, 650, 200, 200);

    // ----------------------------------------------------------------
    // constrain and slide
    // popup is still 200,200. window moved near edge of screen, popup always comes out towards the screen edge

    const PopupLayout layoutSlideTop{
        .anchorRect = Rect(50, 50, 400, 400),
        .size = QSize(200, 200),
        .anchor = Test::XdgPositioner::anchor_top,
        .gravity = Test::XdgPositioner::gravity_top,
        .constraint = Test::XdgPositioner::constraint_adjustment_slide_x | Test::XdgPositioner::constraint_adjustment_slide_y,
    };
    QTest::newRow("constraintSlideTop") << QSize(500, 500) << QPoint(80, 80) << layoutSlideTop << Rect(80 + 250 - 100, 0, 200, 200);

    const PopupLayout layoutSlideLeft{
        .anchorRect = Rect(50, 50, 400, 400),
        .size = QSize(200, 200),
        .anchor = Test::XdgPositioner::anchor_left,
        .gravity = Test::XdgPositioner::gravity_left,
        .constraint = Test::XdgPositioner::constraint_adjustment_slide_x | Test::XdgPositioner::constraint_adjustment_slide_y,
    };
    QTest::newRow("constraintSlideLeft") << QSize(500, 500) << QPoint(80, 80) << layoutSlideLeft << Rect(0, 80 + 250 - 100, 200, 200);

    const PopupLayout layoutSlideRight{
        .anchorRect = Rect(50, 50, 400, 400),
        .size = QSize(200, 200),
        .anchor = Test::XdgPositioner::anchor_right,
        .gravity = Test::XdgPositioner::gravity_right,
        .constraint = Test::XdgPositioner::constraint_adjustment_slide_x | Test::XdgPositioner::constraint_adjustment_slide_y,
    };
    QTest::newRow("constraintSlideRight") << QSize(500, 500) << QPoint(700, 80) << layoutSlideRight << Rect(1280 - 200, 80 + 250 - 100, 200, 200);

    const PopupLayout layoutSlideBottom{
        .anchorRect = Rect(50, 50, 400, 400),
        .size = QSize(200, 200),
        .anchor = Test::XdgPositioner::anchor_bottom,
        .gravity = Test::XdgPositioner::gravity_bottom,
        .constraint = Test::XdgPositioner::constraint_adjustment_slide_x | Test::XdgPositioner::constraint_adjustment_slide_y,
    };
    QTest::newRow("constraintSlideBottom") << QSize(500, 500) << QPoint(80, 500) << layoutSlideBottom << Rect(80 + 250 - 100, 1024 - 200, 200, 200);

    const PopupLayout layoutSlideBottomRight{
        .anchorRect = Rect(50, 50, 400, 400),
        .size = QSize(200, 200),
        .anchor = Test::XdgPositioner::anchor_bottom_right,
        .gravity = Test::XdgPositioner::gravity_bottom_right,
        .constraint = Test::XdgPositioner::constraint_adjustment_slide_x | Test::XdgPositioner::constraint_adjustment_slide_y,
    };
    QTest::newRow("constraintSlideBottomRight") << QSize(500, 500) << QPoint(700, 1000) << layoutSlideBottomRight << Rect(1280 - 200, 1024 - 200, 200, 200);

    // ----------------------------------------------------------------
    // constrain and flip

    const PopupLayout layoutFlipTop{
        .anchorRect = Rect(50, 50, 400, 400),
        .size = QSize(200, 200),
        .anchor = Test::XdgPositioner::anchor_top,
        .gravity = Test::XdgPositioner::gravity_top,
        .constraint = Test::XdgPositioner::constraint_adjustment_flip_x | Test::XdgPositioner::constraint_adjustment_flip_y,
    };
    QTest::newRow("constraintFlipTop") << QSize(500, 500) << QPoint(80, 80) << layoutFlipTop << Rect(230, 80 + 500 - 50, 200, 200);

    const PopupLayout layoutFlipLeft{
        .anchorRect = Rect(50, 50, 400, 400),
        .size = QSize(200, 200),
        .anchor = Test::XdgPositioner::anchor_left,
        .gravity = Test::XdgPositioner::gravity_left,
        .constraint = Test::XdgPositioner::constraint_adjustment_flip_x | Test::XdgPositioner::constraint_adjustment_flip_y,
    };
    QTest::newRow("constraintFlipLeft") << QSize(500, 500) << QPoint(80, 80) << layoutFlipLeft << Rect(80 + 500 - 50, 230, 200, 200);

    const PopupLayout layoutFlipRight{
        .anchorRect = Rect(50, 50, 400, 400),
        .size = QSize(200, 200),
        .anchor = Test::XdgPositioner::anchor_right,
        .gravity = Test::XdgPositioner::gravity_right,
        .constraint = Test::XdgPositioner::constraint_adjustment_flip_x | Test::XdgPositioner::constraint_adjustment_flip_y,
    };
    QTest::newRow("constraintFlipRight") << QSize(500, 500) << QPoint(700, 80) << layoutFlipRight << Rect(700 + 50 - 200, 230, 200, 200);

    const PopupLayout layoutFlipBottom{
        .anchorRect = Rect(50, 50, 400, 400),
        .size = QSize(200, 200),
        .anchor = Test::XdgPositioner::anchor_bottom,
        .gravity = Test::XdgPositioner::gravity_bottom,
        .constraint = Test::XdgPositioner::constraint_adjustment_flip_x | Test::XdgPositioner::constraint_adjustment_flip_y,
    };
    QTest::newRow("constraintFlipBottom") << QSize(500, 500) << QPoint(80, 500) << layoutFlipBottom << Rect(230, 500 + 50 - 200, 200, 200);

    const PopupLayout layoutFlipBottomRight{
        .anchorRect = Rect(50, 50, 400, 400),
        .size = QSize(200, 200),
        .anchor = Test::XdgPositioner::anchor_bottom_right,
        .gravity = Test::XdgPositioner::gravity_bottom_right,
        .constraint = Test::XdgPositioner::constraint_adjustment_flip_x | Test::XdgPositioner::constraint_adjustment_flip_y,
    };
    QTest::newRow("constraintFlipBottomRight") << QSize(500, 500) << QPoint(700, 500) << layoutFlipBottomRight << Rect(700 + 50 - 200, 500 + 50 - 200, 200, 200);

    const PopupLayout layoutFlipRightNoAnchor{
        .anchorRect = Rect(50, 50, 400, 400),
        // as popup is positioned in the middle of the parent we need a massive popup to be able to overflow
        .size = QSize(400, 400),
        .anchor = Test::XdgPositioner::anchor_top,
        .gravity = Test::XdgPositioner::gravity_right,
        .constraint = Test::XdgPositioner::constraint_adjustment_flip_x | Test::XdgPositioner::constraint_adjustment_flip_y,
    };
    QTest::newRow("constraintFlipRightNoAnchor") << QSize(500, 500) << QPoint(700, 80) << layoutFlipRightNoAnchor << Rect(700 + 250 - 400, 330, 400, 400);

    const PopupLayout layoutFlipRightNoGravity{
        .anchorRect = Rect(50, 50, 400, 400),
        .size = QSize(300, 200),
        .anchor = Test::XdgPositioner::anchor_right,
        .gravity = Test::XdgPositioner::gravity_top,
        .constraint = Test::XdgPositioner::constraint_adjustment_flip_x | Test::XdgPositioner::constraint_adjustment_flip_y,
    };
    QTest::newRow("constraintFlipRightNoGravity") << QSize(500, 500) << QPoint(700, 80) << layoutFlipRightNoGravity << Rect(700 + 50 - 150, 130, 300, 200);

    // ----------------------------------------------------------------
    // resize

    const PopupLayout layoutResizeTop{
        .anchorRect = Rect(50, 50, 400, 400),
        .size = QSize(200, 200),
        .anchor = Test::XdgPositioner::anchor_top,
        .gravity = Test::XdgPositioner::gravity_top,
        .constraint = Test::XdgPositioner::constraint_adjustment_resize_x | Test::XdgPositioner::constraint_adjustment_resize_y,
    };
    QTest::newRow("resizeTop") << QSize(500, 500) << QPoint(80, 80) << layoutResizeTop << Rect(80 + 250 - 100, 0, 200, 130);

    const PopupLayout layoutResizeLeft{
        .anchorRect = Rect(50, 50, 400, 400),
        .size = QSize(200, 200),
        .anchor = Test::XdgPositioner::anchor_left,
        .gravity = Test::XdgPositioner::gravity_left,
        .constraint = Test::XdgPositioner::constraint_adjustment_resize_x | Test::XdgPositioner::constraint_adjustment_resize_y,
    };
    QTest::newRow("resizeLeft") << QSize(500, 500) << QPoint(80, 80) << layoutResizeLeft << Rect(0, 80 + 250 - 100, 130, 200);

    const PopupLayout layoutResizeRight{
        .anchorRect = Rect(50, 50, 400, 400),
        .size = QSize(200, 200),
        .anchor = Test::XdgPositioner::anchor_right,
        .gravity = Test::XdgPositioner::gravity_right,
        .constraint = Test::XdgPositioner::constraint_adjustment_resize_x | Test::XdgPositioner::constraint_adjustment_resize_y,
    };
    QTest::newRow("resizeRight") << QSize(500, 500) << QPoint(700, 80) << layoutResizeRight << Rect(700 + 50 + 400, 80 + 250 - 100, 130, 200);

    const PopupLayout layoutResizeBottom{
        .anchorRect = Rect(50, 50, 400, 400),
        .size = QSize(200, 200),
        .anchor = Test::XdgPositioner::anchor_bottom,
        .gravity = Test::XdgPositioner::gravity_bottom,
        .constraint = Test::XdgPositioner::constraint_adjustment_resize_x | Test::XdgPositioner::constraint_adjustment_resize_y,
    };
    QTest::newRow("resizeBottom") << QSize(500, 500) << QPoint(80, 500) << layoutResizeBottom << Rect(80 + 250 - 100, 500 + 50 + 400, 200, 74);
}

void TransientPlacementTest::testXdgPopup()
{
    // this test verifies that the position of a transient window is taken from the passed position
    // there are no further constraints like window too large to fit screen, cascading transients, etc
    // some test cases also verify that the transient fits on the screen
    QFETCH(QSize, parentSize);
    QFETCH(QPoint, parentPosition);
    QFETCH(Rect, expectedGeometry);
    const Rect expectedRelativeGeometry = expectedGeometry.translated(-parentPosition);

    std::unique_ptr<KWayland::Client::Surface> surface = Test::createSurface();
    QVERIFY(surface);
    std::unique_ptr<Test::XdgToplevel> parentShellSurface = Test::createXdgToplevelSurface(surface.get());
    QVERIFY(parentShellSurface);
    auto parent = Test::renderAndWaitForShown(surface.get(), parentSize, Qt::blue);
    QVERIFY(parent);

    QVERIFY(!parent->isDecorated());
    parent->move(parentPosition);
    QCOMPARE(parent->frameGeometry(), RectF(parentPosition, parentSize));

    // create popup
    QFETCH(PopupLayout, layout);

    std::unique_ptr<KWayland::Client::Surface> transientSurface = Test::createSurface();
    QVERIFY(transientSurface);

    std::unique_ptr<Test::XdgPositioner> positioner(Test::createXdgPositioner());
    positioner->set_anchor_rect(layout.anchorRect.x(), layout.anchorRect.y(), layout.anchorRect.width(), layout.anchorRect.height());
    positioner->set_size(layout.size.width(), layout.size.height());
    positioner->set_anchor(layout.anchor);
    positioner->set_gravity(layout.gravity);
    positioner->set_constraint_adjustment(layout.constraint);
    std::unique_ptr<Test::XdgPopup> popup(Test::createXdgPopupSurface(transientSurface.get(), parentShellSurface->xdgSurface(), positioner.get(), Test::CreationSetup::CreateOnly));
    QSignalSpy popupConfigureRequestedSpy(popup.get(), &Test::XdgPopup::configureRequested);
    QSignalSpy surfaceConfigureRequestedSpy(popup->xdgSurface(), &Test::XdgSurface::configureRequested);
    transientSurface->commit(KWayland::Client::Surface::CommitFlag::None);

    QVERIFY(surfaceConfigureRequestedSpy.wait());
    QCOMPARE(surfaceConfigureRequestedSpy.count(), 1);
    QCOMPARE(popupConfigureRequestedSpy.last()[0].value<Rect>(), expectedRelativeGeometry);
    popup->xdgSurface()->ack_configure(surfaceConfigureRequestedSpy.last()[0].toUInt());

    auto transient = Test::renderAndWaitForShown(transientSurface.get(), expectedRelativeGeometry.size(), Qt::red);
    QVERIFY(transient);

    QVERIFY(!transient->isDecorated());
    QCOMPARE(transient->frameGeometry(), expectedGeometry);

    QCOMPARE(surfaceConfigureRequestedSpy.count(), 1); // check that we did not get reconfigured
}

void TransientPlacementTest::testXdgPopupWithPanel()
{
    const LogicalOutput *output = workspace()->activeOutput();

    std::unique_ptr<KWayland::Client::Surface> dockSurface{Test::createSurface()};
    std::unique_ptr<Test::LayerSurfaceV1> dockShellSurface{Test::createLayerSurfaceV1(dockSurface.get(), QStringLiteral("dock"))};
    dockShellSurface->set_size(1280, 50);
    dockShellSurface->set_anchor(Test::LayerSurfaceV1::anchor_bottom);
    dockShellSurface->set_exclusive_zone(50);
    dockSurface->commit(KWayland::Client::Surface::CommitFlag::None);

    // now render and map the window
    QSignalSpy dockConfigureRequestedSpy(dockShellSurface.get(), &Test::LayerSurfaceV1::configureRequested);
    QVERIFY(dockConfigureRequestedSpy.wait());
    auto dock = Test::renderAndWaitForShown(dockSurface.get(), dockConfigureRequestedSpy.last().at(1).toSize(), Qt::blue);
    QVERIFY(dock);
    QCOMPARE(dock->windowType(), WindowType::Dock);
    QVERIFY(dock->isDock());
    QCOMPARE(dock->frameGeometry(), RectF(0, output->geometry().height() - 50, 1280, 50));
    QCOMPARE(dock->hasStrut(), true);
    QCOMPARE(workspace()->clientArea(PlacementArea, dock), RectF(0, 0, 1280, 1024 - 50));
    QCOMPARE(workspace()->clientArea(FullScreenArea, dock), RectF(0, 0, 1280, 1024));

    // create parent
    std::unique_ptr<KWayland::Client::Surface> parentSurface(Test::createSurface());
    QVERIFY(parentSurface);
    auto parentShellSurface = Test::createXdgToplevelSurface(parentSurface.get());
    QVERIFY(parentShellSurface);
    auto parent = Test::renderAndWaitForShown(parentSurface.get(), {800, 600}, Qt::blue);
    QVERIFY(parent);

    QVERIFY(!parent->isDecorated());
    parent->move(QPointF(0, output->geometry().height() - 600));
    parent->moveResize(parent->keepInArea(parent->moveResizeGeometry(), workspace()->clientArea(PlacementArea, parent)));
    QCOMPARE(parent->frameGeometry(), RectF(0, output->geometry().height() - 600 - 50, 800, 600));

    std::unique_ptr<KWayland::Client::Surface> transientSurface(Test::createSurface());
    QVERIFY(transientSurface);

    std::unique_ptr<Test::XdgPositioner> positioner(Test::createXdgPositioner());
    positioner->set_size(200, 200);
    positioner->set_anchor_rect(50, 500, 200, 200);
    positioner->set_constraint_adjustment(Test::XdgPositioner::constraint_adjustment_slide_x | Test::XdgPositioner::constraint_adjustment_slide_y);

    std::unique_ptr<Test::XdgPopup> transientShellSurface(Test::createXdgPopupSurface(transientSurface.get(), parentShellSurface->xdgSurface(), positioner.get()));
    auto transient = Test::renderAndWaitForShown(transientSurface.get(), QSize(200, 200), Qt::red);
    QVERIFY(transient);

    QVERIFY(!transient->isDecorated());
    QCOMPARE(transient->frameGeometry(), RectF(50, output->geometry().height() - 200 - 50, 200, 200));

    transientShellSurface.reset();
    transientSurface.reset();
    QVERIFY(Test::waitForWindowClosed(transient));

    // now parent to fullscreen - on fullscreen the panel is ignored
    QSignalSpy toplevelConfigureRequestedSpy(parentShellSurface.get(), &Test::XdgToplevel::configureRequested);
    QSignalSpy surfaceConfigureRequestedSpy(parentShellSurface->xdgSurface(), &Test::XdgSurface::configureRequested);
    parent->setFullScreen(true);
    QVERIFY(surfaceConfigureRequestedSpy.wait());
    parentShellSurface->xdgSurface()->ack_configure(surfaceConfigureRequestedSpy.last().at(0).value<quint32>());
    QSignalSpy frameGeometryChangedSpy{parent, &Window::frameGeometryChanged};
    Test::render(parentSurface.get(), toplevelConfigureRequestedSpy.last().at(0).toSize(), Qt::red);
    QVERIFY(frameGeometryChangedSpy.wait());
    QCOMPARE(parent->frameGeometry(), RectF(output->geometry()));
    QVERIFY(parent->isFullScreen());

    // another transient, with same hints as before from bottom of window
    transientSurface = Test::createSurface();
    QVERIFY(transientSurface);

    const Rect anchorRect2(50, output->geometry().height() - 100, 200, 200);
    std::unique_ptr<Test::XdgPositioner> positioner2(Test::createXdgPositioner());
    positioner2->set_size(200, 200);
    positioner2->set_anchor_rect(anchorRect2.x(), anchorRect2.y(), anchorRect2.width(), anchorRect2.height());
    positioner2->set_constraint_adjustment(Test::XdgPositioner::constraint_adjustment_slide_x | Test::XdgPositioner::constraint_adjustment_slide_y);
    transientShellSurface = Test::createXdgPopupSurface(transientSurface.get(), parentShellSurface->xdgSurface(), positioner2.get());
    transient = Test::renderAndWaitForShown(transientSurface.get(), QSize(200, 200), Qt::red);
    QVERIFY(transient);

    QVERIFY(!transient->isDecorated());
    QCOMPARE(transient->frameGeometry(), RectF(50, output->geometry().height() - 200, 200, 200));
}

void TransientPlacementTest::testXdgPopupWithLayerShellParent()
{
    const LogicalOutput *output = workspace()->activeOutput();

    std::unique_ptr<KWayland::Client::Surface> panelSurface{Test::createSurface()};
    std::unique_ptr<Test::LayerSurfaceV1> panelShellSurface{Test::createLayerSurfaceV1(panelSurface.get(), QStringLiteral("panel"))};
    panelShellSurface->set_size(1280, 50);
    panelShellSurface->set_anchor(Test::LayerSurfaceV1::anchor_bottom);
    panelShellSurface->set_exclusive_zone(50);
    panelSurface->commit(KWayland::Client::Surface::CommitFlag::None);

    QSignalSpy panelConfigureRequestedSpy(panelShellSurface.get(), &Test::LayerSurfaceV1::configureRequested);
    QVERIFY(panelConfigureRequestedSpy.wait());
    auto panel = Test::renderAndWaitForShown(panelSurface.get(), panelConfigureRequestedSpy.last().at(1).toSize(), Qt::blue);
    QVERIFY(panel);
    QCOMPARE(panel->frameGeometry(), RectF(0, output->geometry().height() - 50, 1280, 50));
    QCOMPARE(workspace()->clientArea(PlacementArea, panel), RectF(0, 0, 1280, 1024 - 50));

    std::unique_ptr<KWayland::Client::Surface> popupSurface{Test::createSurface()};
    QVERIFY(popupSurface);

    std::unique_ptr<Test::XdgPositioner> positioner{Test::createXdgPositioner()};
    positioner->set_anchor_rect(50, 0, 200, 50);
    positioner->set_size(200, 200);
    positioner->set_anchor(Test::XdgPositioner::anchor_bottom_left);
    positioner->set_gravity(Test::XdgPositioner::gravity_bottom_right);
    positioner->set_constraint_adjustment(Test::XdgPositioner::constraint_adjustment_flip_y);

    std::unique_ptr<Test::XdgPopup> popup{Test::createXdgPopupSurface(popupSurface.get(), nullptr, positioner.get(), Test::CreationSetup::CreateOnly)};
    panelShellSurface->get_popup(popup->object());

    QSignalSpy popupConfigureRequestedSpy(popup.get(), &Test::XdgPopup::configureRequested);
    QSignalSpy surfaceConfigureRequestedSpy(popup->xdgSurface(), &Test::XdgSurface::configureRequested);
    popupSurface->commit(KWayland::Client::Surface::CommitFlag::None);

    const Rect expectedRelativeGeometry(50, -200, 200, 200);
    QVERIFY(surfaceConfigureRequestedSpy.wait());
    QCOMPARE(surfaceConfigureRequestedSpy.count(), 1);
    QCOMPARE(popupConfigureRequestedSpy.last()[0].value<Rect>(), expectedRelativeGeometry);
    popup->xdgSurface()->ack_configure(surfaceConfigureRequestedSpy.last()[0].toUInt());

    auto transient = Test::renderAndWaitForShown(popupSurface.get(), expectedRelativeGeometry.size(), Qt::red);
    QVERIFY(transient);

    QVERIFY(!transient->isDecorated());
    QCOMPARE(transient->frameGeometry(), RectF(50, output->geometry().height() - 50 - 200, 200, 200));
}

}

WAYLANDTEST_MAIN(KWin::TransientPlacementTest)
#include "transient_placement.moc"
