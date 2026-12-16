/*
    SPDX-FileCopyrightText: 2011 Martin Gräßlin <mgraesslin@kde.org>
    SPDX-FileCopyrightText: 2020 David Edmundson <davidedmundson@kde.org>
    SPDX-FileCopyrightText: 2021 Vlad Zahorodnii <vlad.zahorodnii@kde.org>

    SPDX-License-Identifier: GPL-2.0-or-later
*/

#include "windowthumbnailitem.h"
#include "compositor.h"
#include "core/renderbackend.h"
#include "core/renderdevice.h"
#include "core/rendertarget.h"
#include "core/renderviewport.h"
#include "effect/effect.h"
#include "opengl/eglcontext.h"
#include "opengl/glframebuffer.h"
#include "opengl/gltexture.h"
#include "scene/itemrenderer.h"
#include "scene/windowitem.h"
#include "scene/workspacescene.h"
#include "scripting_logging.h"
#include "window.h"
#include "workspace.h"

#include <QOpenGLContext>
#include <QQuickWindow>
#include <QRunnable>
#include <QSGImageNode>
#include <QSGTextureProvider>
#include <QScopeGuard>

namespace KWin
{

namespace
{

RectF untransformedVisibleGeometry(const Window *window)
{
    if (const WindowItem *item = window->windowItem()) {
        return item->boundingRect().translated(item->position());
    }
    return window->visibleGeometry();
}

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

static bool useGlThumbnails()
{
    static bool qtQuickIsSoftware = QStringList({QStringLiteral("software"), QStringLiteral("softwarecontext")}).contains(QQuickWindow::sceneGraphBackend());
    return Compositor::self()->backend() && Compositor::self()->backend()->compositingType() == OpenGLCompositing && !qtQuickIsSoftware;
}

WindowThumbnailSource::WindowThumbnailSource(RenderDevice *device, QQuickWindow *view, Window *handle)
    : m_view(view)
    , m_handle(handle)
    , m_renderDevice(device)
    , m_context(device ? device->eglContext() : nullptr)
{
    connect(handle, &Window::frameGeometryChanged, this, [this]() {
        m_dirty = true;
        Q_EMIT changed();
    });
    connect(handle, &Window::damaged, this, [this]() {
        m_dirty = true;
        Q_EMIT changed();
    });

    connect(kwinApp()->scene(), &WorkspaceScene::preFrameRender, this, &WindowThumbnailSource::update);

    m_handle->refOffscreenRendering();
}

WindowThumbnailSource::~WindowThumbnailSource()
{
    if (m_handle) {
        m_handle->unrefOffscreenRendering();
    }

    if (!m_offscreenTexture) {
        return;
    }
    auto context = m_context;
    if ((!context || context->isFailed()) && m_renderDevice) {
        context = m_renderDevice->eglContext();
    }
    const bool hasContext = QOpenGLContext::currentContext()
        || (context && context->makeCurrent());
    if (hasContext && m_context && EglContext::currentContext() && !m_context->isCompatibleWith(EglContext::currentContext())) {
        EglContext::currentContext()->doneCurrent();
    }
    m_offscreenTarget.reset();
    m_offscreenTexture.reset();

    if (m_acquireFence && (QOpenGLContext::currentContext() || EglContext::currentContext())) {
        glDeleteSync(m_acquireFence);
        m_acquireFence = 0;
    }
}

std::shared_ptr<WindowThumbnailSource> WindowThumbnailSource::getOrCreate(QQuickWindow *window, Window *handle)
{
    using WindowThumbnailSourceKey = std::pair<QQuickWindow *, Window *>;
    const WindowThumbnailSourceKey key{window, handle};

    static std::map<WindowThumbnailSourceKey, std::weak_ptr<WindowThumbnailSource>> sources;
    auto [entry, inserted] = sources.try_emplace(key);
    auto &source = entry->second;
    if (!source.expired()) {
        return source.lock();
    }

    auto s = std::make_shared<WindowThumbnailSource>(Compositor::self()->primaryDevice(), window, handle);
    source = s;

    if (inserted) {
        // The weak entry survives source recreation. Track each pair only once and
        // disconnect both callbacks when either endpoint goes away.
        QObject::connect(handle, &Window::destroyed, window, [key]() {
            sources.erase(key);
        });
        QObject::connect(window, &QQuickWindow::destroyed, handle, [key]() {
            sources.erase(key);
        });
    }
    return s;
}

WindowThumbnailSource::Frame WindowThumbnailSource::acquire()
{
    return Frame{
        .texture = m_offscreenTexture,
        .fence = std::exchange(m_acquireFence, nullptr),
    };
}

void WindowThumbnailSource::update()
{
    if (m_acquireFence || !m_dirty || !m_handle || !m_renderDevice) {
        return;
    }
    Q_ASSERT(m_view);

    WindowItem *windowItem = m_handle->windowItem();
    if (!windowItem) {
        return;
    }

    const RectF geometry = untransformedVisibleGeometry(m_handle);
    const qreal devicePixelRatio = m_view->devicePixelRatio();
    const QSize textureSize = geometry.toAlignedRect().size() * devicePixelRatio;
    if (textureSize.isEmpty()) {
        return;
    }

    const auto context = m_renderDevice->eglContext();
    if (!context || !context->makeCurrent()) {
        return;
    }

    if (m_context != context) {
        if (m_offscreenTexture) {
            const bool compatible = m_context && m_context->isCompatibleWith(context.get());
            if (!compatible) {
                context->doneCurrent();
            }
            m_offscreenTarget.reset();
            m_offscreenTexture.reset();
            if (m_acquireFence && compatible) {
                glDeleteSync(m_acquireFence);
            }
            m_acquireFence = 0;
            if (!compatible && !context->makeCurrent()) {
                m_context.reset();
                return;
            }
        }
        m_context = context;
    }

    if (!m_offscreenTexture || m_offscreenTexture->size() != textureSize) {
        m_offscreenTarget.reset();
        m_offscreenTexture = GLTexture::allocate(GL_RGBA8, textureSize);
        if (!m_offscreenTexture) {
            return;
        }
        m_offscreenTexture->setContentTransform(OutputTransform::FlipY);
        m_offscreenTexture->setFilter(GL_LINEAR);
        m_offscreenTexture->setWrapMode(GL_CLAMP_TO_EDGE);
        m_offscreenTarget = std::make_unique<GLFramebuffer>(m_offscreenTexture.get());
        if (!m_offscreenTarget->valid()) {
            m_offscreenTarget.reset();
            m_offscreenTexture.reset();
            return;
        }
    }

    RenderTarget offscreenRenderTarget(m_offscreenTarget.get());
    RenderViewport offscreenViewport(geometry, devicePixelRatio, offscreenRenderTarget, QPoint());

    // The thumbnail must be rendered using kwin's opengl context as VAOs are not
    // shared across contexts. Unfortunately, this also introduces a latency of 1
    // frame, which is not ideal, but it is acceptable for things such as thumbnails.
    const int mask = Scene::PAINT_WINDOW_TRANSFORMED;
    ItemRenderer *renderer = kwinApp()->scene()->renderer(m_renderDevice);
    if (!renderer) {
        return;
    }
    {
        if (!renderer->beginFrame(offscreenRenderTarget, offscreenViewport)) {
            return;
        }
        const auto endFrame = qScopeGuard([renderer, context]() {
            if (EglContext::currentContext() == context.get() || (context && context->makeCurrent())) {
                renderer->endFrame();
            }
        });
        renderer->renderBackground(offscreenRenderTarget, offscreenViewport, offscreenRenderTarget.transformedRect());
        const WindowPaintData data = untransformedWindowPaintData(windowItem);
        if (!renderer->renderItem(offscreenRenderTarget, offscreenViewport, windowItem, mask, Region::infinite(), data, {}, {})) {
            return;
        }
    }

    // The fence is needed to avoid the case where qtquick renderer starts using
    // the texture while all rendering commands to it haven't completed yet.
    m_dirty = false;
    m_acquireFence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);

    Q_EMIT changed();
}

class ThumbnailTextureProvider : public QSGTextureProvider
{
public:
    explicit ThumbnailTextureProvider(QQuickWindow *window);

    QSGTexture *texture() const override;
    void setTexture(const std::shared_ptr<GLTexture> &nativeTexture);
    void setTexture(QSGTexture *texture);

private:
    QQuickWindow *m_window;
    std::shared_ptr<GLTexture> m_nativeTexture;
    std::unique_ptr<QSGTexture> m_texture;
};

ThumbnailTextureProvider::ThumbnailTextureProvider(QQuickWindow *window)
    : m_window(window)
{
}

QSGTexture *ThumbnailTextureProvider::texture() const
{
    return m_texture.get();
}

void ThumbnailTextureProvider::setTexture(const std::shared_ptr<GLTexture> &nativeTexture)
{
    if (m_nativeTexture != nativeTexture) {
        const GLuint textureId = nativeTexture->texture();
        m_nativeTexture = nativeTexture;
        m_texture.reset(QNativeInterface::QSGOpenGLTexture::fromNative(textureId, m_window,
                                                                       nativeTexture->size(),
                                                                       QQuickWindow::TextureHasAlphaChannel));
        m_texture->setFiltering(QSGTexture::Linear);
        m_texture->setHorizontalWrapMode(QSGTexture::ClampToEdge);
        m_texture->setVerticalWrapMode(QSGTexture::ClampToEdge);
    }

    // The textureChanged signal must be emitted also if only texture data changes.
    Q_EMIT textureChanged();
}

void ThumbnailTextureProvider::setTexture(QSGTexture *texture)
{
    m_nativeTexture = nullptr;
    m_texture.reset(texture);
    Q_EMIT textureChanged();
}

class ThumbnailTextureProviderCleanupJob : public QRunnable
{
public:
    explicit ThumbnailTextureProviderCleanupJob(ThumbnailTextureProvider *provider)
        : m_provider(provider)
    {
    }

    void run() override
    {
        m_provider.reset();
    }

private:
    std::unique_ptr<ThumbnailTextureProvider> m_provider;
};

WindowThumbnailItem::WindowThumbnailItem(QQuickItem *parent)
    : QQuickItem(parent)
{
    setFlag(ItemHasContents);

    // NOTE this can't use the normal GPU reset handling of Qt,
    // since the source uses KWin's OpenGL context.
    connect(Compositor::self(), &Compositor::aboutToStop, this, &WindowThumbnailItem::releaseOpenGlResources);
    connect(Compositor::self(), &Compositor::compositingToggled, this, [this](bool active) {
        if (active) {
            updateSource();
        }
    });
}

WindowThumbnailItem::~WindowThumbnailItem()
{
    if (m_provider) {
        if (window()) {
            window()->scheduleRenderJob(new ThumbnailTextureProviderCleanupJob(m_provider),
                                        QQuickWindow::AfterSynchronizingStage);
        } else {
            qCCritical(KWIN_SCRIPTING) << "Can't destroy thumbnail texture provider because window is null";
        }
    }
}

void WindowThumbnailItem::releaseResources()
{
    if (m_provider) {
        window()->scheduleRenderJob(new ThumbnailTextureProviderCleanupJob(m_provider),
                                    QQuickWindow::AfterSynchronizingStage);
        m_provider = nullptr;
    }
}

void WindowThumbnailItem::invalidateSceneGraph()
{
    delete m_provider;
    m_provider = nullptr;
    m_source.reset();
}

void WindowThumbnailItem::itemChange(QQuickItem::ItemChange change, const QQuickItem::ItemChangeData &value)
{
    if (change == QQuickItem::ItemSceneChange) {
        updateSource();
    }
    QQuickItem::itemChange(change, value);
}

bool WindowThumbnailItem::isTextureProvider() const
{
    return true;
}

QSGTextureProvider *WindowThumbnailItem::textureProvider() const
{
    if (QQuickItem::isTextureProvider()) {
        return QQuickItem::textureProvider();
    }
    if (!m_provider) {
        m_provider = new ThumbnailTextureProvider(window());
    }
    return m_provider;
}

void WindowThumbnailItem::releaseOpenGlResources()
{
    m_source.reset();
    if (m_provider) {
        m_provider->setTexture(nullptr);
    }
}

void WindowThumbnailItem::updateSource()
{
    if (useGlThumbnails() && window() && m_client) {
        m_source = WindowThumbnailSource::getOrCreate(window(), m_client);
        connect(m_source.get(), &WindowThumbnailSource::changed, this, &WindowThumbnailItem::update);
    } else {
        m_source.reset();
    }
}

QSGNode *WindowThumbnailItem::updatePaintNode(QSGNode *oldNode, QQuickItem::UpdatePaintNodeData *)
{
    if (!m_source) {
        return oldNode;
    }

    auto [texture, acquireFence] = m_source->acquire();
    if (!texture) {
        return oldNode;
    }

    // Wait for rendering commands to the offscreen texture complete if there are any.
    if (acquireFence) {
        glWaitSync(acquireFence, 0, GL_TIMEOUT_IGNORED);
        glDeleteSync(acquireFence);
    }

    if (!m_provider) {
        m_provider = new ThumbnailTextureProvider(window());
    }
    m_provider->setTexture(texture);

    QSGImageNode *node = static_cast<QSGImageNode *>(oldNode);
    if (!node) {
        node = window()->createImageNode();
        node->setFiltering(QSGTexture::Linear);
    }
    node->setTexture(m_provider->texture());
    node->setTextureCoordinatesTransform(QSGImageNode::NoTransform);
    node->setRect(paintedRect());

    return node;
}

QUuid WindowThumbnailItem::wId() const
{
    return m_wId;
}

void WindowThumbnailItem::setWId(const QUuid &wId)
{
    if (m_wId == wId) {
        return;
    }
    m_wId = wId;
    if (!m_wId.isNull()) {
        setClient(workspace()->findWindow(wId));
    } else if (m_client) {
        m_client = nullptr;
        updateSource();
        updateImplicitSize();
        Q_EMIT clientChanged();
    }

    Q_EMIT wIdChanged();
}

Window *WindowThumbnailItem::client() const
{
    return m_client;
}

int WindowThumbnailItem::plasmaFusionThumbnailSourceLifecycleVersion() const
{
    return 1;
}

void WindowThumbnailItem::setClient(Window *client)
{
    if (m_client == client) {
        return;
    }
    if (m_client) {
        disconnect(m_client, &Window::frameGeometryChanged,
                   this, &WindowThumbnailItem::updateImplicitSize);
    }
    m_client = client;
    if (m_client) {
        connect(m_client, &Window::frameGeometryChanged,
                this, &WindowThumbnailItem::updateImplicitSize);
        setWId(m_client->internalId());
    } else {
        setWId(QUuid());
    }
    updateSource();
    updateImplicitSize();
    Q_EMIT clientChanged();
}

void WindowThumbnailItem::updateImplicitSize()
{
    QSize frameSize;
    if (m_client) {
        frameSize = m_client->frameGeometry().toAlignedRect().size();
    }
    setImplicitSize(frameSize.width(), frameSize.height());
}
RectF WindowThumbnailItem::paintedRect() const
{
    if (!m_client) {
        return RectF();
    }

    const RectF visibleGeometry = untransformedVisibleGeometry(m_client);
    const RectF frameGeometry = m_client->frameGeometry();
    const QSizeF scaled = QSizeF(frameGeometry.size()).scaled(boundingRect().size(), Qt::KeepAspectRatio);

    const qreal xScale = scaled.width() / frameGeometry.width();
    const qreal yScale = scaled.height() / frameGeometry.height();

    RectF paintedRect(boundingRect().x() + (boundingRect().width() - scaled.width()) / 2,
                      boundingRect().y() + (boundingRect().height() - scaled.height()) / 2,
                      visibleGeometry.width() * xScale,
                      visibleGeometry.height() * yScale);

    paintedRect.moveLeft(paintedRect.x() + (visibleGeometry.x() - frameGeometry.x()) * xScale);
    paintedRect.moveTop(paintedRect.y() + (visibleGeometry.y() - frameGeometry.y()) * yScale);

    return paintedRect;
}

} // namespace KWin

#include "moc_windowthumbnailitem.cpp"
