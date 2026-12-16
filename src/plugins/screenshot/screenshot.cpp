/*
    KWin - the KDE window manager
    This file is part of the KDE project.

    SPDX-FileCopyrightText: 2010 Martin Gräßlin <mgraesslin@kde.org>
    SPDX-FileCopyrightText: 2021 Vlad Zahorodnii <vlad.zahorodnii@kde.org>

    SPDX-License-Identifier: GPL-2.0-or-later
*/
#include "screenshot.h"
#include "anonymousfile.h"
#include "screenshotdbusinterface2.h"
#include "screenshotdbusinterface3.h"

#include "compositor.h"
#include "core/gpumanager.h"
#include "core/graphicsbufferallocator.h"
#include "core/output.h"
#include "core/pixelgrid.h"
#include "core/renderbackend.h"
#include "core/renderdevice.h"
#include "core/rendertarget.h"
#include "core/renderviewport.h"
#include "effect/effect.h"
#include "opengl/eglcontext.h"
#include "scene/decorationitem.h"
#include "scene/item.h"
#include "scene/itemrenderer.h"
#include "scene/shadowitem.h"
#include "scene/surfaceitem.h"
#include "scene/windowitem.h"
#include "scene/workspacescene.h"
#include "screenshotlayer.h"
#include "window.h"
#include "workspace.h"

#include <QPainter>

namespace KWin
{

static bool shouldFilterWindowFromCapture(Window *window, std::optional<pid_t> pidToHide)
{
    return window->excludeFromCapture() || (pidToHide.has_value() && window->pid() == *pidToHide);
}

static WindowPaintData untransformedWindowPaintData(const WindowItem *windowItem)
{
    WindowPaintData data;
    if (!windowItem) {
        return data;
    }
    const QTransform transform = windowItem->transform();
    if (!transform.isIdentity() && transform.type() <= QTransform::TxScale) {
        bool invertible = false;
        const QTransform inverted = transform.inverted(&invertible);
        if (invertible) {
            data.setXScale(inverted.m11());
            data.setYScale(inverted.m22());
            data.setXTranslation(inverted.dx());
            data.setYTranslation(inverted.dy());
        }
    }
    return data;
}

std::optional<ScreenShotBuffer> ScreenShotBuffer::from(RenderDevice *device, GraphicsBuffer *buffer, FileDescriptor &&sync, qreal devicePixelRatio)
{
    const QSize size = buffer->size();
    const int bytesPerPixel = 4;
    const int bytesPerLine = size.width() * bytesPerPixel;
    const int sizeInBytes = size.height() * bytesPerLine;

    const auto info = FormatInfo::get(buffer->format());
    if (!info || !info->qimageFormat) {
        return std::nullopt;
    }

    FileDescriptor fd = AnonymousFile::allocate("screenshot", sizeInBytes);
    if (!fd) {
        return std::nullopt;
    }

    MemoryMap memoryMap = MemoryMap(sizeInBytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd.get(), 0);
    if (!memoryMap.isValid()) {
        return std::nullopt;
    }

    QImage target(static_cast<uchar *>(memoryMap.data()), size.width(), size.height(), bytesPerLine, *info->qimageFormat);
    device->download(buffer, std::move(sync), target);

    return ScreenShotBuffer{
        .map = std::move(memoryMap),
        .file = std::move(fd),
        .size = size,
        .bytesPerLine = bytesPerLine,
        .format = *info->qimageFormat,
        .devicePixelRatio = devicePixelRatio,
    };
}

ScreenShotManager::ScreenShotManager()
    : m_dbusInterface2(new ScreenShotDBusInterface2(this))
    , m_dbusInterface3(new ScreenShotDBusInterface3(this))
{
}

ScreenShotManager::~ScreenShotManager()
{
}

// TODO share code with the screencast plugin?

std::optional<ScreenShotBuffer> ScreenShotManager::takeScreenShot(LogicalOutput *screen, ScreenShotFlags flags, std::optional<pid_t> pidToHide)
{
    if (!screen) {
        return std::nullopt;
    }
    RenderDevice *device = Compositor::self()->primaryDevice();
    RenderBackend *backend = Compositor::self()->backend();
    if (!device || !backend) {
        return std::nullopt;
    }

    qreal scale = 1.0;
    if (flags & ScreenShotNativeResolution) {
        scale = screen->scale();
    }
    const QSize nativeSize = (screen->geometryF().size() * scale).toSize();
    if (nativeSize.isEmpty()) {
        return std::nullopt;
    }

    GraphicsBuffer *buffer = device->allocator()->allocate(GraphicsBufferOptions{
        .size = nativeSize,
        .format = DRM_FORMAT_XRGB8888,
        .modifiers = backend->supportedFormats()[DRM_FORMAT_XRGB8888],
        .software = false,
        .scanout = false,
        .render = true,
    });
    if (!buffer) {
        return std::nullopt;
    }
    auto dropBuffer = qScopeGuard([buffer]() {
        buffer->drop();
    });

    ScreenshotLayer layer(screen, buffer);
    if (!layer.preparePresentationTest()) {
        return std::nullopt;
    }

    SceneView sceneView(kwinApp()->scene(), screen, nullptr, &layer, device, nullptr);
    std::unique_ptr<ItemTreeView> cursorView;
    if (!(flags & ScreenShotIncludeCursor)) {
        cursorView = std::make_unique<ItemTreeView>(&sceneView, kwinApp()->scene()->cursorItem(), screen,
                                                    nullptr, nullptr, nullptr);
        cursorView->setExclusive(true);
    }
    sceneView.addWindowFilter([pidToHide](Window *window) {
        return shouldFilterWindowFromCapture(window, pidToHide);
    });
    sceneView.setViewport(screen->geometryF());
    sceneView.setScale(scale);

    sceneView.prePaint();
    const auto _ = qScopeGuard([&sceneView]() {
        sceneView.postPaint();
    });

    const auto beginInfo = layer.beginFrame();
    if (!beginInfo) {
        return std::nullopt;
    }
    auto [sync, damage] = sceneView.paint(*beginInfo, QPoint(), nullptr);
    if (!layer.endFrame(damage, sync.duplicate(), nullptr)) {
        return std::nullopt;
    }

    return ScreenShotBuffer::from(device, buffer, std::move(sync), scale);
}

std::optional<ScreenShotBuffer> ScreenShotManager::takeScreenShot(const Rect &area, ScreenShotFlags flags, std::optional<pid_t> pidToHide)
{
    const auto outputs = workspace()->outputs();
    if (outputs.isEmpty()) {
        return std::nullopt;
    }
    RenderDevice *device = Compositor::self()->primaryDevice();
    RenderBackend *backend = Compositor::self()->backend();
    if (!device || !backend) {
        return std::nullopt;
    }

    qreal scale = 1.0;
    if (flags & ScreenShotNativeResolution) {
        for (LogicalOutput *output : outputs) {
            scale = std::max(scale, output->scale());
        }
    }
    const QSize nativeSize = area.size() * scale;
    if (nativeSize.isEmpty()) {
        return std::nullopt;
    }

    GraphicsBuffer *buffer = device->allocator()->allocate(GraphicsBufferOptions{
        .size = nativeSize,
        .format = DRM_FORMAT_XRGB8888,
        .modifiers = backend->supportedFormats()[DRM_FORMAT_XRGB8888],
        .software = false,
        .scanout = false,
        .render = true,
    });
    if (!buffer) {
        return std::nullopt;
    }
    auto dropBuffer = qScopeGuard([buffer]() {
        buffer->drop();
    });

    LogicalOutput *primaryOutput = outputs.front();
    ScreenshotLayer layer(primaryOutput, buffer);
    if (!layer.preparePresentationTest()) {
        return std::nullopt;
    }

    SceneView sceneView(kwinApp()->scene(), primaryOutput, nullptr, &layer, device, nullptr);
    std::unique_ptr<ItemTreeView> cursorView;
    if (!(flags & ScreenShotIncludeCursor)) {
        cursorView = std::make_unique<ItemTreeView>(&sceneView, kwinApp()->scene()->cursorItem(), primaryOutput,
                                                    nullptr, nullptr, nullptr);
        cursorView->setExclusive(true);
    }
    sceneView.addWindowFilter([pidToHide](Window *window) {
        return shouldFilterWindowFromCapture(window, pidToHide);
    });
    sceneView.setViewport(area);
    sceneView.setScale(scale);

    sceneView.prePaint();
    const auto _ = qScopeGuard([&sceneView]() {
        sceneView.postPaint();
    });

    const auto beginInfo = layer.beginFrame();
    if (!beginInfo) {
        return std::nullopt;
    }
    auto [sync, damage] = sceneView.paint(*beginInfo, QPoint(), nullptr);
    if (!layer.endFrame(damage, sync.duplicate(), nullptr)) {
        return std::nullopt;
    }

    return ScreenShotBuffer::from(device, buffer, std::move(sync), scale);
}

std::optional<ScreenShotBuffer> ScreenShotManager::takeScreenShot(Window *window, ScreenShotFlags flags)
{
    if (!window || window->excludeFromCapture() || !window->windowItem()) {
        return std::nullopt;
    }

    RenderDevice *device = Compositor::self()->primaryDevice();
    RenderBackend *backend = Compositor::self()->backend();
    if (!device || !backend) {
        return std::nullopt;
    }

    const qreal scale = window->targetScale();
    WindowItem *windowItem = window->windowItem();
    RectF geometry = windowItem->boundingRect().translated(windowItem->position());
    if (windowItem->decorationItem() && !(flags & ScreenShotIncludeDecoration)) {
        geometry = window->clientGeometry();
    } else if (!(flags & ScreenShotIncludeShadow)) {
        geometry = window->frameGeometry();
    }
    const QSize nativeSize = (geometry.size() * scale).toSize();
    if (nativeSize.isEmpty()) {
        return std::nullopt;
    }

    GraphicsBuffer *buffer = device->allocator()->allocate(GraphicsBufferOptions{
        .size = nativeSize,
        .format = DRM_FORMAT_ARGB8888,
        .modifiers = backend->supportedFormats()[DRM_FORMAT_ARGB8888],
        .software = false,
        .scanout = false,
        .render = true,
    });
    if (!buffer) {
        return std::nullopt;
    }
    auto dropBuffer = qScopeGuard([buffer]() {
        buffer->drop();
    });

    WorkspaceScene *scene = kwinApp()->scene();
    auto renderer = scene->renderer(device);
    if (!renderer) {
        return std::nullopt;
    }

    OutputLayerBeginFrameInfo beginInfo{
        .renderTarget = RenderTarget(buffer, OutputTransform::Normal),
        .repaint = Region::infinite(),
    };
    const auto renderInfo = renderer->beginFrame(beginInfo, nullptr, nullptr);
    if (!renderInfo) {
        return std::nullopt;
    }
    bool ended = false;
    const auto endFrameOnFailure = qScopeGuard([renderer, &ended]() {
        if (ended) {
            return;
        }
        if (const auto context = renderer->context();
            EglContext::currentContext() == context || (context && context->makeCurrent())) {
            std::ignore = renderer->endFrame(Region{}, nullptr, nullptr);
        }
    });
    RenderViewport viewport(geometry, scale, renderInfo->renderTarget, QPoint());

    renderer->renderBackground(renderInfo->renderTarget, viewport, Region::infinite());
    const WindowPaintData data = untransformedWindowPaintData(windowItem);
    const bool windowRender = renderer->renderItem(renderInfo->renderTarget, viewport, windowItem, Scene::PAINT_WINDOW_TRANSFORMED, Region::infinite(), data, [flags, w = windowItem](Item *item) {
        const bool deco = flags & ScreenShotFlag::ScreenShotIncludeDecoration;
        const bool shadow = deco && (flags & ScreenShotFlag::ScreenShotIncludeShadow);
        return (!deco && item == w->decorationItem())
            || (!shadow && item == w->shadowItem());
    }, {});
    if (!windowRender) {
        return std::nullopt;
    }
    if ((flags & ScreenShotFlag::ScreenShotIncludeCursor) && scene->cursorItem()->isVisible()) {
        if (!renderer->renderItem(renderInfo->renderTarget, viewport, scene->cursorItem(), 0, Region::infinite(), WindowPaintData{}, {}, {})) {
            return std::nullopt;
        }
    }
    ended = true;
    FileDescriptor sync = renderer->endFrame(Region::infinite(), nullptr, nullptr);

    return ScreenShotBuffer::from(device, buffer, std::move(sync), scale);
}

} // namespace KWin

#include "moc_screenshot.cpp"
