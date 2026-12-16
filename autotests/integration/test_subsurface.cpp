/*
    SPDX-FileCopyrightText: 2026 Xaver Hugl <xaver.hugl@kde.org>

    SPDX-License-Identifier: GPL-2.0-or-later
*/

#include "core/graphicsbuffer.h"
#include "core/region.h"
#include "kwin_wayland_test.h"
#include "wayland/subcompositor.h"
#include "wayland/surface.h"
#include "wayland_server.h"

#include <KWayland/Client/buffer.h>
#include <KWayland/Client/shm_pool.h>
#include <KWayland/Client/subsurface.h>

#include <QTemporaryFile>
#include <wayland-client-protocol.h>

namespace KWin
{

class SubsurfaceTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void init();
    void cleanup();

    void doubleCommitDamage();
    void testDoubleCommit();
    void testDoubleCommitAttachAfterEmpty();
    void testDoubleCommitReplaceAndDestroyBuffer();
    void testDoubleCommitDestroyedNestedSubsurfaces();
};

void SubsurfaceTest::initTestCase()
{
    qRegisterMetaType<Window *>();

    QVERIFY(waylandServer()->init(qAppName()));
    kwinApp()->start();
    Test::setOutputConfig({
        Rect(0, 0, 1280, 1024),
    });
}

void SubsurfaceTest::init()
{
    QVERIFY(Test::setupWaylandConnection());
}

void SubsurfaceTest::cleanup()
{
    Test::destroyWaylandConnection();
}

void SubsurfaceTest::doubleCommitDamage()
{
    // This test verifies that committing a synchronized subsurface twice
    // before committing the parent doesn't throw away damage requests
    Test::XdgToplevelWindow window;
    QVERIFY(window.show());

    std::unique_ptr<KWayland::Client::Surface> surface = Test::createSurface();
    const auto subsurface = Test::createSubSurface(surface.get(), window.m_surface.get());
    Test::render(surface.get(), QSize(10, 10), Qt::red);
    QVERIFY(window.presentWait());

    SurfaceInterface *kwinSurface = window.m_window->surface()->above().front()->surface();
    QVERIFY(kwinSurface);

    QSignalSpy damaged(kwinSurface, &SurfaceInterface::damaged);

    // damage from a first commit must not be overwritten by a second commit
    surface->damageBuffer(QRect(0, 0, 10, 10));
    surface->commit(KWayland::Client::Surface::CommitFlag::None);
    // commit it again, before committing the parent
    surface->commit(KWayland::Client::Surface::CommitFlag::None);
    // commit the parent
    QVERIFY(window.presentWait());
    QCOMPARE(damaged.count(), 1);
    QCOMPARE(damaged.first().last().value<Region>(), Region(0, 0, 10, 10));

    // damage from each commit should be added together
    damaged.clear();
    surface->damageBuffer(QRect(0, 0, 5, 5));
    surface->commit(KWayland::Client::Surface::CommitFlag::None);
    surface->damageBuffer(QRect(5, 5, 5, 5));
    surface->commit(KWayland::Client::Surface::CommitFlag::None);
    QVERIFY(window.presentWait());
    QCOMPARE(damaged.count(), 1);
    QCOMPARE(damaged.first().last().value<Region>(), Region(0, 0, 5, 5) | Rect(5, 5, 5, 5));
}

void SubsurfaceTest::testDoubleCommit()
{
    // This test verifies that committing a nested subsurface twice
    // doesn't block the transaction when the parent surface is committed
    Test::XdgToplevelWindow window;
    QVERIFY(window.show());

    std::unique_ptr<KWayland::Client::Surface> surface1 = Test::createSurface();
    const auto subsurface1 = Test::createSubSurface(surface1.get(), window.m_surface.get());
    Test::render(surface1.get(), QSize(10, 10), Qt::red);
    std::unique_ptr<KWayland::Client::Surface> surface2 = Test::createSurface();
    const auto subsurface2 = Test::createSubSurface(surface2.get(), surface1.get());
    Test::render(surface2.get(), QSize(10, 10), Qt::red);
    QVERIFY(window.presentWait());

    SurfaceInterface *kwinSurface = window.m_window->surface()->above().front()->surface();
    QVERIFY(kwinSurface);

    surface2->commit(KWayland::Client::Surface::CommitFlag::None);
    surface1->commit(KWayland::Client::Surface::CommitFlag::None);
    surface2->commit(KWayland::Client::Surface::CommitFlag::None);
    surface1->commit(KWayland::Client::Surface::CommitFlag::None);

    QVERIFY(window.presentWait());
}

void SubsurfaceTest::testDoubleCommitAttachAfterEmpty()
{
    // Verify that merging a buffer-bearing nested synchronized subsurface commit into an
    // earlier bufferless commit updates TransactionEntry::buffer instead of dereferencing null.
    Test::XdgToplevelWindow window;
    QVERIFY(window.show());

    std::unique_ptr<KWayland::Client::Surface> surface1 = Test::createSurface();
    const auto subsurface1 = Test::createSubSurface(surface1.get(), window.m_surface.get());
    Test::render(surface1.get(), QSize(10, 10), Qt::red);
    std::unique_ptr<KWayland::Client::Surface> surface2 = Test::createSurface();
    const auto subsurface2 = Test::createSubSurface(surface2.get(), surface1.get());
    Test::render(surface2.get(), QSize(10, 10), Qt::red);
    surface1->commit(KWayland::Client::Surface::CommitFlag::None);
    QVERIFY(window.presentWait());

    SurfaceInterface *kwinSurface1 = window.m_window->surface()->above().front()->surface();
    QVERIFY(kwinSurface1);
    SurfaceInterface *kwinSurface2 = kwinSurface1->above().front()->surface();
    QVERIFY(kwinSurface2);
    QVERIFY(kwinSurface2->isMapped());

    surface2->commit(KWayland::Client::Surface::CommitFlag::None);
    surface1->commit(KWayland::Client::Surface::CommitFlag::None);

    Test::render(surface2.get(), QSize(20, 20), Qt::blue);
    surface1->commit(KWayland::Client::Surface::CommitFlag::None);

    QVERIFY(window.presentWait());
    QVERIFY(kwinSurface2->isMapped());
    QVERIFY(kwinSurface2->buffer());
    QCOMPARE(kwinSurface2->buffer()->size(), QSize(20, 20));
}

void SubsurfaceTest::testDoubleCommitReplaceAndDestroyBuffer()
{
    // Verify that replacing a pending buffer in Transaction::merge() transfers ownership to the
    // new buffer so destroying wl_buffer after commit does not free the pending buffer early.
    Test::XdgToplevelWindow window;
    QVERIFY(window.show());

    std::unique_ptr<KWayland::Client::Surface> surface1 = Test::createSurface();
    const auto subsurface1 = Test::createSubSurface(surface1.get(), window.m_surface.get());
    Test::render(surface1.get(), QSize(10, 10), Qt::red);
    std::unique_ptr<KWayland::Client::Surface> surface2 = Test::createSurface();
    const auto subsurface2 = Test::createSubSurface(surface2.get(), surface1.get());
    Test::render(surface2.get(), QSize(10, 10), Qt::red);
    surface1->commit(KWayland::Client::Surface::CommitFlag::None);
    QVERIFY(window.presentWait());

    SurfaceInterface *kwinSurface1 = window.m_window->surface()->above().front()->surface();
    QVERIFY(kwinSurface1);
    SurfaceInterface *kwinSurface2 = kwinSurface1->above().front()->surface();
    QVERIFY(kwinSurface2);
    QVERIFY(kwinSurface2->isMapped());

    QImage img1(QSize(20, 20), QImage::Format_ARGB32_Premultiplied);
    img1.fill(Qt::green);
    auto buf1 = Test::waylandShmPool()->createBuffer(img1).toStrongRef();
    QVERIFY(buf1);
    buf1->setUsed(true);
    surface2->attachBuffer(buf1);
    surface2->damage(QRect(QPoint(0, 0), img1.size()));
    surface2->commit(KWayland::Client::Surface::CommitFlag::None);
    surface1->commit(KWayland::Client::Surface::CommitFlag::None);
    QVERIFY(Test::waylandSync());
    QVERIFY(!buf1->isReleased());

    constexpr int width = 30;
    constexpr int height = 30;
    constexpr int stride = width * 4;
    constexpr int byteSize = stride * height;
    QTemporaryFile shmFile;
    QVERIFY(shmFile.open());
    QVERIFY(shmFile.resize(byteSize));
    wl_shm_pool *pool = wl_shm_create_pool(Test::waylandShmPool()->shm(), shmFile.handle(), byteSize);
    QVERIFY(pool);
    wl_buffer *buf2 = wl_shm_pool_create_buffer(pool, 0, width, height, stride, WL_SHM_FORMAT_ARGB8888);
    QVERIFY(buf2);
    wl_shm_pool_destroy(pool);

    surface2->attachBuffer(buf2);
    surface2->damage(QRect(0, 0, width, height));
    surface2->commit(KWayland::Client::Surface::CommitFlag::None);
    wl_buffer_destroy(buf2);
    QVERIFY(Test::waylandSync());

    surface1->commit(KWayland::Client::Surface::CommitFlag::None);
    QVERIFY(window.presentWait());

    QVERIFY(kwinSurface2->isMapped());
    QVERIFY(kwinSurface2->buffer());
    QCOMPARE(kwinSurface2->buffer()->size(), QSize(width, height));
    QVERIFY(Test::waylandSync());
    QVERIFY(buf1->isReleased());
    buf1->setUsed(false);
}

void SubsurfaceTest::testDoubleCommitDestroyedNestedSubsurfaces()
{
    // Verify that merging nested transactions containing destroyed surfaces skips null entries.
    Test::XdgToplevelWindow window;
    QVERIFY(window.show());

    std::unique_ptr<KWayland::Client::Surface> surface1 = Test::createSurface();
    const auto subsurface1 = Test::createSubSurface(surface1.get(), window.m_surface.get());
    Test::render(surface1.get(), QSize(10, 10), Qt::red);

    std::unique_ptr<KWayland::Client::Surface> surface2 = Test::createSurface();
    const auto subsurface2 = Test::createSubSurface(surface2.get(), surface1.get());
    Test::render(surface2.get(), QSize(10, 10), Qt::red);
    surface1->commit(KWayland::Client::Surface::CommitFlag::None);
    QVERIFY(window.presentWait());

    std::unique_ptr<KWayland::Client::Surface> childA = Test::createSurface();
    auto subChildA = Test::createSubSurface(childA.get(), surface2.get());
    Test::render(childA.get(), QSize(8, 8), Qt::green);
    surface2->commit(KWayland::Client::Surface::CommitFlag::None);
    surface1->commit(KWayland::Client::Surface::CommitFlag::None);
    subChildA.reset();
    childA.reset();

    std::unique_ptr<KWayland::Client::Surface> childB = Test::createSurface();
    auto subChildB = Test::createSubSurface(childB.get(), surface2.get());
    Test::render(childB.get(), QSize(12, 12), Qt::blue);
    surface2->commit(KWayland::Client::Surface::CommitFlag::None);
    subChildB.reset();
    childB.reset();
    QVERIFY(Test::waylandSync());

    surface1->commit(KWayland::Client::Surface::CommitFlag::None);
    QVERIFY(window.presentWait());
}

}

WAYLANDTEST_MAIN(KWin::SubsurfaceTest)
#include "test_subsurface.moc"
