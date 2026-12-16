/*
    SPDX-FileCopyrightText: 2021 Vlad Zahorodnii <vlad.zahorodnii@kde.org>
    SPDX-FileCopyrightText: 2025 David Redondo <kde@david-redondo.de>

    SPDX-License-Identifier: GPL-2.0-or-later
*/

#include "windowscreencastsource.h"
#include "screencastutils.h"

#include "compositor.h"
#include "core/rendertarget.h"
#include "core/renderviewport.h"
#include "effect/effect.h"
#include "input.h"
#include "opengl/eglcontext.h"
#include "opengl/glframebuffer.h"
#include "opengl/gltexture.h"
#include "scene/itemrenderer.h"
#include "scene/windowitem.h"
#include "scene/workspacescene.h"
#include "workspace.h"

#include <QScopeGuard>

#include <drm_fourcc.h>

namespace KWin
{

namespace
{

WindowPaintData untransformedWindowPaintData(const WindowItem *windowItem)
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

} // namespace

WindowScreenCastSource::WindowScreenCastSource(Window *window)
    : ScreenCastSource()
{
    add(window);

    connect(workspace(), &Workspace::windowAdded, this, [this](Window *window) {
        if (window->isPopupWindow() && m_windows.contains(window->transientFor())) {
            add(window);
            if (m_active) {
                Q_EMIT frame();
            }
        }
    });
}

WindowScreenCastSource::~WindowScreenCastSource()
{
    pause();
}

void WindowScreenCastSource::add(Window *window)
{
    Q_ASSERT(!m_windows.contains(window));
    m_windows.push_back(window);

    connect(window, &Window::closed, this, [this, window] {
        m_windows.removeOne(window);
        if (m_active) {
            unwatch(window);
        }
        if (m_windows.empty()) {
            Q_EMIT closed();
        } else if (m_active) {
            Q_EMIT frame();
        }
    });

    if (m_active) {
        watch(window);
    }

    for (const auto child : window->transients()) {
        if (child->readyForPainting() && child->isPopupWindow()) {
            add(child);
        }
    }
}

void WindowScreenCastSource::watch(Window *window)
{
    window->refOffscreenRendering();
    connect(window, &Window::damaged, this, &WindowScreenCastSource::frame);
    connect(window, &Window::excludeFromCaptureChanged, this, &WindowScreenCastSource::frame);
}

void WindowScreenCastSource::unwatch(Window *window)
{
    window->unrefOffscreenRendering();
    disconnect(window, &Window::damaged, this, &WindowScreenCastSource::frame);
    disconnect(window, &Window::excludeFromCaptureChanged, this, &WindowScreenCastSource::frame);
}

quint32 WindowScreenCastSource::drmFormat() const
{
    return DRM_FORMAT_ARGB8888;
}

QSize WindowScreenCastSource::textureSize() const
{
    if (m_windows.isEmpty()) {
        return QSize();
    }
    return (boundingRect().size() * m_windows[0]->targetScale()).toSize();
}

qreal WindowScreenCastSource::devicePixelRatio() const
{
    if (m_windows.isEmpty()) {
        return 1.0;
    }
    return m_windows[0]->targetScale();
}

void WindowScreenCastSource::setRenderCursor(bool enable)
{
    m_renderCursor = enable;
}

void WindowScreenCastSource::setNextPresentationTimestamp(std::chrono::nanoseconds timestamp, uint32_t refreshRate)
{
    // TODO use the timestamp for rendering, once we have a SceneView to do that with
}

ScreenCastSource::RenderResult WindowScreenCastSource::render(QImage *target, const Region &bufferDamage)
{
    const auto offscreenTexture = GLTexture::allocate(GL_RGBA8, target->size());
    if (!offscreenTexture) {
        return {};
    }
    offscreenTexture->setContentTransform(OutputTransform::FlipY);

    GLFramebuffer offscreenTarget(offscreenTexture.get());
    if (!offscreenTarget.valid()) {
        return {};
    }
    const auto result = render(&offscreenTarget, Region::infinite());
    if (result.status == RenderResult::Status::Finished) {
        grabTexture(offscreenTexture.get(), target);
    }
    return result;
}

ScreenCastSource::RenderResult WindowScreenCastSource::render(GLFramebuffer *target, const Region &bufferDamage)
{
    if (m_windows.isEmpty()) {
        return {};
    }
    RenderTarget renderTarget(target);
    RenderViewport viewport(boundingRect(), devicePixelRatio(), renderTarget, QPoint());

    WorkspaceScene *scene = kwinApp()->scene();
    auto renderer = scene->renderer(m_renderDevice);
    if (!renderer) {
        return {};
    }

    if (!renderer->beginFrame(renderTarget, viewport)) {
        return {};
    }
    const auto context = m_eglContext;
    const auto endFrame = qScopeGuard([renderer, context]() {
        if (EglContext::currentContext() == context.get() || (context && context->makeCurrent())) {
            renderer->endFrame();
        }
    });
    glClearColor(0.0, 0.0, 0.0, 0.0);
    glClear(GL_COLOR_BUFFER_BIT);
    const bool rootExcluded = m_windows.front()->excludeFromCapture();
    if (!rootExcluded) {
        for (const auto &window : m_windows) {
            if (window->excludeFromCapture() || !window->windowItem()) {
                continue;
            }
            const WindowPaintData data = untransformedWindowPaintData(window->windowItem());
            if (!renderer->renderItem(renderTarget, viewport, window->windowItem(), Scene::PAINT_WINDOW_TRANSFORMED, Region::infinite(), data, {}, {})) {
                return {RenderResult::Status::FailedAfterStart};
            }
        }
        if (m_renderCursor && scene->cursorItem()->isVisible()) {
            if (!renderer->renderItem(renderTarget, viewport, scene->cursorItem(), 0, Region::infinite(), WindowPaintData{}, {}, {})) {
                return {RenderResult::Status::FailedAfterStart};
            }
        }
    }
    return {RenderResult::Status::Finished, Rect(QPoint(), target->size())};
}

uint WindowScreenCastSource::refreshRate() const
{
    if (m_windows.isEmpty() || !m_windows[0]->output()) {
        return 60'000;
    }
    return m_windows[0]->output()->refreshRate();
}

void WindowScreenCastSource::pause()
{
    if (!m_active) {
        return;
    }

    for (const auto &window : std::as_const(m_windows)) {
        unwatch(window);
    }
    m_active = false;
}

void WindowScreenCastSource::resume()
{
    if (m_active) {
        return;
    }

    for (const auto &window : std::as_const(m_windows)) {
        watch(window);
    }
    Q_EMIT frame();

    m_active = true;
}

bool WindowScreenCastSource::includesCursor(Cursor *cursor) const
{
    if (Cursors::self()->isCursorHidden()) {
        return false;
    }

    if (!boundingRect().intersects(cursor->geometry())) {
        return false;
    }

    return m_windows.contains(input()->findToplevel(cursor->pos()));
}

QPointF WindowScreenCastSource::mapFromGlobal(const QPointF &point) const
{
    return point - boundingRect().topLeft();
}

RectF WindowScreenCastSource::mapFromGlobal(const RectF &rect) const
{
    return rect.translated(-boundingRect().topLeft());
}

RectF WindowScreenCastSource::boundingRect() const
{
    RectF boundingRect;
    for (const auto &window : m_windows) {
        boundingRect = boundingRect.united(window->frameGeometry());
    }
    return boundingRect;
}

} // namespace KWin

#include "moc_windowscreencastsource.cpp"
