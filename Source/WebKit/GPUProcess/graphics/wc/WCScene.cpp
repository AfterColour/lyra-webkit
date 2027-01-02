/*
 * Copyright (C) 2021 Sony Interactive Entertainment Inc.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. AND ITS CONTRIBUTORS ``AS IS''
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 * THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL APPLE INC. OR ITS CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF
 * THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "config.h"
#include "WCScene.h"

#if USE(GRAPHICS_LAYER_WC)

#include "RemoteGraphicsContextGL.h"
#include "RemoteWCLayerTreeHost.h"
#include "StreamConnectionWorkQueue.h"
#include "WCContentBuffer.h"
#include "WCContentBufferManager.h"
#include "WCRemoteFrameHostLayerManager.h"
#include "WCSceneContext.h"
#include "WCTileTextureRegistry.h"
#include "WCUpdateInfo.h"
#include <WebCore/BitmapTexturePool.h>
#include <WebCore/FloatRoundedRect.h>
#include <WebCore/NativeImage.h>
#include <WebCore/ShareableBitmap.h>
#include <WebCore/TextureMapper.h>
#include <WebCore/TextureMapperGLHeaders.h>
#include <WebCore/TextureMapperLayer.h>
#include <WebCore/TextureMapperPlatformLayer.h>
#include <WebCore/TextureMapperSparseBackingStore.h>
#include <WebCore/MediaTraceWin.h>
#include <wtf/RunLoop.h>
#include <EGL/egl.h>
#include <cstdio>
#include <cstdlib>
#include <windows.h>
#include <wtf/TZoneMallocInlines.h>
#include <wtf/UniqueRef.h>

namespace WebKit {

// Developer tool (Lyra): MYBROWSER_DUMP_FRAME=<prefix> writes what the window shows (the frame just
// composited, read back from the swap chain) to <prefix>-<scene>.bmp, at most ten times a second.
// Only Lyra's own picture is read: nothing else on the screen.
static void dumpFrameIfAsked(uint64_t sceneID, const WebCore::IntSize& size)
{
    static const char* prefix = getenv("MYBROWSER_DUMP_FRAME");
    if (!prefix || !*prefix || size.isEmpty())
        return;
    static HashMap<uint64_t, MonotonicTime> lastDump;
    auto now = MonotonicTime::now();
    auto it = lastDump.find(sceneID + 1);
    if (it != lastDump.end() && now - it->value < 100_ms)
        return;
    lastDump.set(sceneID + 1, now);
    const int w = size.width(), h = size.height();
    Vector<uint8_t> pixels(static_cast<size_t>(w) * h * 4);
    glReadPixels(0, 0, w, h, GL_BGRA, GL_UNSIGNED_BYTE, pixels.mutableSpan().data());
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s-%llu.bmp", prefix, static_cast<unsigned long long>(sceneID));
    FILE* f = fopen(path, "wb");
    if (!f)
        return;
    BITMAPFILEHEADER fh { };
    BITMAPINFOHEADER ih { };
    ih.biSize = sizeof(ih);
    ih.biWidth = w;
    ih.biHeight = h; // GL rows go bottom-up, like a bottom-up BMP
    ih.biPlanes = 1;
    ih.biBitCount = 32;
    ih.biCompression = BI_RGB;
    fh.bfType = 0x4D42;
    fh.bfOffBits = sizeof(fh) + sizeof(ih);
    fh.bfSize = fh.bfOffBits + static_cast<DWORD>(pixels.size());
    fwrite(&fh, sizeof(fh), 1, f);
    fwrite(&ih, sizeof(ih), 1, f);
    fwrite(pixels.span().data(), 1, pixels.size(), f);
    fclose(f);
}

WTF_MAKE_TZONE_ALLOCATED_IMPL(WCScene);

struct WCScene::Layer final : public WCContentBuffer::Client {
    WTF_MAKE_TZONE_ALLOCATED_INLINE(WCScene::Layer);
public:
    explicit Layer(WCScene& scene)
        : scene(scene)
    {
    }
    ~Layer()
    {
        if (contentBuffer)
            contentBuffer->setClient(nullptr);
        if (hostIdentifier)
            WCRemoteFrameHostLayerManager::singleton().releaseRemoteFrameHostLayer(*hostIdentifier, scene.m_sceneID);
    }

    // WCContentBuffer::Client
    void platformLayerWillBeDestroyed() override
    {
        contentBuffer = nullptr;
        texmapLayer->setContentsLayer(nullptr);
    }

    bool contentBufferNeedsDisplay() override
    {
        return scene.requestRecomposite();
    }

    WCScene& scene;

    const UniqueRef<WebCore::TextureMapperLayer> texmapLayer { makeUniqueRef<WebCore::TextureMapperLayer>() };
    std::unique_ptr<WebCore::TextureMapperSparseBackingStore> backingStore;
    std::unique_ptr<WebCore::TextureMapperLayer> backdropLayer;
    WCContentBuffer* contentBuffer { nullptr };
    Markable<WebCore::LayerHostingContextIdentifier> hostIdentifier;

    // Lyra: what the scrolling tree last did to this layer. Moves with an older sequence number
    // (an update of the main thread that arrives after newer scrolling-thread moves) are ignored.
    uint64_t scrollingSequence { 0 };
    WebCore::FloatPoint position;
    WebCore::FloatPoint boundsOrigin;

    // Lyra: for partial repaints (WCScene::damageForUpdate).
    WebCore::IntSize backingStoreSize;
    WebCore::Color backgroundColor; // shown while the layer has no backing store
    bool hasBackdropFilters { false };
};

// Scenes alive on the scene thread, for recomposites dispatched to it (a scene is destroyed by a
// task on the same thread, possibly queued ahead of the recomposite).
static HashMap<uint64_t, WCScene*>& liveScenes()
{
    static NeverDestroyed<HashMap<uint64_t, WCScene*>> scenes;
    return scenes;
}

// Lyra: a driver reset (TDR), a driver update or a switch between GPUs removes the D3D11 device.
// ANGLE then answers the next present with EGL_CONTEXT_LOST, and every texture is gone, Skia's
// glyph atlas included: pages stayed black or showed garbled text until Lyra was restarted. The
// GPU process ends instead; the UI process starts a new one, and every page draws again on a new
// device (DrawingAreaWC makes its layer tree again when the GPU process connection closes).
static void exitIfDeviceLost(const char* where)
{
    if (eglGetError() != EGL_CONTEXT_LOST)
        return;
    WTFLogAlways("GPU process: the graphics device was lost (%s); exiting so that a new GPU process draws the pages", where);
    MEDIA_TRACE("GPU: device lost at %s, exiting", where);
    TerminateProcess(GetCurrentProcess(), 0);
}

void WCScene::initialize(WCSceneContext& context)
{
    static uint64_t lastSceneID;
    m_sceneID = ++lastSceneID;
    liveScenes().add(m_sceneID, this);
    // The creation of the TextureMapper needs an active OpenGL context.
    m_context = &context;
    if (!m_context->makeContextCurrent())
        return;
    m_textureMapper = m_context->createTextureMapper();
}

WCScene::WCScene(WebCore::ProcessIdentifier webProcessIdentifier, bool usesOffscreenRendering)
    : m_webProcessIdentifier(webProcessIdentifier)
    , m_usesOffscreenRendering(usesOffscreenRendering)
{
}

WCScene::~WCScene()
{
    if (m_sceneID)
        liveScenes().remove(m_sceneID);
    if (m_context && m_sceneID && m_context->activeSceneID == m_sceneID)
        m_context->activeSceneID = 0;
    if (!m_context->makeContextCurrent())
        return;
    m_textureMapper = nullptr;
}

std::optional<UpdateInfo> WCScene::update(WCUpdateInfo&& update)
{
    MEDIA_TRACE_TIME("GPU: scene update total");
    if (!m_context->makeContextCurrent()) {
        exitIfDeviceLost("update");
        return std::nullopt;
    }
    m_textureMapper->releaseUnusedTexturesNow();

    // Before the update changes the layers: the damage is mapped with the last frame's geometry.
    auto damage = damageForUpdate(update);

    for (auto id : update.addedLayers) {
        auto layer = makeUnique<Layer>(*this);
        m_layers.add(id, WTF::move(layer));
    }

    for (auto& layerUpdate : update.changedLayers) {
        auto layer = m_layers.get(layerUpdate.id);
        if (!layer) {
            // MyBrowser: a layer this scene never got (out of sync with the web process); skip it
            // rather than crash the GPU process.
            MEDIA_TRACE("update for an unknown layer ignored");
            continue;
        }
        if (layerUpdate.changes & WCLayerChange::Children) {
            Vector<WebCore::TextureMapperLayer*> children;
            for (auto id : layerUpdate.children) {
                if (auto child = m_layers.get(id))
                    children.append(&child->texmapLayer.get());
            }
            layer->texmapLayer->setChildren(WTF::move(children));
        }
        if (layerUpdate.changes & WCLayerChange::MaskLayer) {
            WebCore::TextureMapperLayer* maskLayer = nullptr;
            if (layerUpdate.maskLayer) {
                if (auto mask = m_layers.get(*layerUpdate.maskLayer))
                    maskLayer = &mask->texmapLayer.get();
            }
            layer->texmapLayer->setMaskLayer(maskLayer);
        }
        if (layerUpdate.changes & WCLayerChange::ReplicaLayer) {
            WebCore::TextureMapperLayer* replicaLayer = nullptr;
            if (layerUpdate.replicaLayer) {
                if (auto replica = m_layers.get(*layerUpdate.replicaLayer))
                    replicaLayer = &replica->texmapLayer.get();
            }
            layer->texmapLayer->setReplicaLayer(replicaLayer);
        }
        if (layerUpdate.changes & WCLayerChange::Position && layer->scrollingSequence <= update.scrollingSequence) {
            layer->texmapLayer->setPosition(layerUpdate.position);
            layer->position = layerUpdate.position;
        }
        if (layerUpdate.changes & WCLayerChange::AnchorPoint)
            layer->texmapLayer->setAnchorPoint(layerUpdate.anchorPoint);
        if (layerUpdate.changes & WCLayerChange::Size)
            layer->texmapLayer->setSize(layerUpdate.size);
        if (layerUpdate.changes & WCLayerChange::BoundsOrigin && layer->scrollingSequence <= update.scrollingSequence) {
            layer->texmapLayer->setBoundsOrigin(layerUpdate.boundsOrigin);
            layer->boundsOrigin = layerUpdate.boundsOrigin;
        }
        if (layerUpdate.changes & WCLayerChange::Preserves3D)
            layer->texmapLayer->setPreserves3D(layerUpdate.preserves3D);
        if (layerUpdate.changes & WCLayerChange::ContentsRect)
            layer->texmapLayer->setContentsRect(layerUpdate.contentsRect);
        if (layerUpdate.changes & WCLayerChange::ContentsClippingRect)
            layer->texmapLayer->setContentsClippingRect(layerUpdate.contentsClippingRect);
        if (layerUpdate.changes & WCLayerChange::ContentsRectClipsDescendants)
            layer->texmapLayer->setContentsRectClipsDescendants(layerUpdate.contentsRectClipsDescendants);
        if (layerUpdate.changes & WCLayerChange::ContentsVisible)
            layer->texmapLayer->setContentsVisible(layerUpdate.contentsVisible);
        if (layerUpdate.changes & WCLayerChange::BackfaceVisibility)
            layer->texmapLayer->setBackfaceVisibility(layerUpdate.backfaceVisibility);
        if (layerUpdate.changes & WCLayerChange::MasksToBounds)
            layer->texmapLayer->setMasksToBounds(layerUpdate.masksToBounds);
        if (layerUpdate.changes & WCLayerChange::Background) {
            if (layerUpdate.background.hasBackingStore) {
                if (!layer->backingStore) {
                    layer->backingStore = makeUnique<WebCore::TextureMapperSparseBackingStore>();
                    auto& backingStore = *layer->backingStore;
                    layer->texmapLayer->setBackgroundColor({ });
                    layer->texmapLayer->setBackingStore(&backingStore);
                }
                auto& backingStore = *layer->backingStore;
                backingStore.setSize(layerUpdate.background.backingStoreSize, layerUpdate.background.startsOver);
                layer->backingStoreSize = layerUpdate.background.backingStoreSize;
                for (auto& tileUpdate : layerUpdate.background.tileUpdates) {
                    if (tileUpdate.willRemove)
                        backingStore.removeTile(tileUpdate.index);
                    else {
                        MEDIA_TRACE_TIME("GPU: upload tile");
#if USE(SKIA)
                        if (auto bufferIdentifier = tileUpdate.backingStore.acceleratedBufferIdentifier()) {
                            // GPU-painted tile: copy texture to texture.
                            auto entry = WCTileTextureRegistry::singleton().get(m_webProcessIdentifier, *bufferIdentifier);
                            if (!entry)
                                MEDIA_TRACE("GPU-painted tile %llu was not published", static_cast<unsigned long long>(bufferIdentifier->toUInt64()));
                            else if (entry->textureID) {
                                backingStore.updateContentsFromTexture(tileUpdate.index, entry->textureID, tileUpdate.dirtyRect);
                            } else if (entry->image) {
                                MEDIA_TRACE("tile from pixel copy");
                                backingStore.updateContents(tileUpdate.index, *entry->image, tileUpdate.dirtyRect);
                            }
                            continue;
                        }
#endif
                        auto bitmap = tileUpdate.backingStore.bitmap();
                        if (bitmap) {
                            if (RefPtr image = WebCore::NativeImage::create(bitmap->createPlatformImage(WebCore::BackingStoreCopy::DontCopyBackingStore)))
                                backingStore.updateContents(tileUpdate.index, *image, tileUpdate.dirtyRect);
                        }
                    }
                }
            } else {
                layer->texmapLayer->setBackgroundColor(layerUpdate.background.color);
                layer->backgroundColor = layerUpdate.background.color;
                layer->texmapLayer->setBackingStore(nullptr);
                layer->backingStore = nullptr;
                layer->backingStoreSize = { };
            }
        }
        if (layerUpdate.changes & WCLayerChange::SolidColor)
            layer->texmapLayer->setSolidColor(layerUpdate.solidColor);
        if (layerUpdate.changes & WCLayerChange::ShowDebugBorder)
            layer->texmapLayer->setShowDebugBorder(layerUpdate.showDebugBorder);
        if (layerUpdate.changes & WCLayerChange::DebugBorderColor)
            layer->texmapLayer->setDebugBorderColor(layerUpdate.debugBorderColor);
        if (layerUpdate.changes & WCLayerChange::DebugBorderWidth)
            layer->texmapLayer->setDebugBorderWidth(layerUpdate.debugBorderWidth);
        if (layerUpdate.changes & WCLayerChange::ShowRepaintCounter)
            layer->texmapLayer->setShowRepaintCounter(layerUpdate.showRepaintCounter);
        if (layerUpdate.changes & WCLayerChange::RepaintCount)
            layer->texmapLayer->setRepaintCount(layerUpdate.repaintCount);
        if (layerUpdate.changes & WCLayerChange::Opacity)
            layer->texmapLayer->setOpacity(layerUpdate.opacity);
        if (layerUpdate.changes & WCLayerChange::Blending) {
            layer->texmapLayer->setBlendMode(layerUpdate.blending.blendMode);
            layer->texmapLayer->setIsolatesBlending(layerUpdate.blending.isolatesBlending);
        }
        if (layerUpdate.changes & WCLayerChange::Transform)
            layer->texmapLayer->setTransform(layerUpdate.transform);
        if (layerUpdate.changes & WCLayerChange::ChildrenTransform)
            layer->texmapLayer->setChildrenTransform(layerUpdate.childrenTransform);
        if (layerUpdate.changes & WCLayerChange::Filters)
            layer->texmapLayer->setFilters(layerUpdate.filters);
        if (layerUpdate.changes & WCLayerChange::BackdropFilters || layerUpdate.changes & WCLayerChange::BackdropFiltersRect) {
            if (!layer->backdropLayer) {
                layer->backdropLayer = makeUnique<WebCore::TextureMapperLayer>();
                layer->backdropLayer->setAnchorPoint({ });
                layer->backdropLayer->setContentsVisible(true);
                layer->backdropLayer->setMasksToBounds(true);
            }
        }
        if (layerUpdate.changes & WCLayerChange::BackdropFilters) {
            layer->hasBackdropFilters = !layerUpdate.backdropFilters.isEmpty();
            if (layerUpdate.backdropFilters.isEmpty())
                layer->texmapLayer->setBackdropLayer(nullptr);
            else {
                layer->backdropLayer->setFilters(layerUpdate.backdropFilters);
                layer->texmapLayer->setBackdropLayer(layer->backdropLayer.get());
            }
        }
        if (layerUpdate.changes & WCLayerChange::BackdropFiltersRect) {
            layer->backdropLayer->setSize(layerUpdate.backdropFiltersRect.rect().size());
            layer->backdropLayer->setPosition(layerUpdate.backdropFiltersRect.rect().location());
            layer->texmapLayer->setBackdropFiltersRect(layerUpdate.backdropFiltersRect);
        }
        if (layerUpdate.changes & WCLayerChange::PlatformLayer) {
            if (!layerUpdate.platformLayer.hasLayer) {
                if (layer->contentBuffer) {
                    layer->contentBuffer->setClient(nullptr);
                    layer->contentBuffer = nullptr;
                }
                layer->texmapLayer->setContentsLayer(nullptr);
            } else {
                WCContentBuffer* contentBuffer = nullptr;
                for (auto identifier : layerUpdate.platformLayer.identifiers)
                    contentBuffer = WCContentBufferManager::singleton().releaseContentBufferIdentifier(m_webProcessIdentifier, identifier);
                if (contentBuffer) {
                    if (layer->contentBuffer)
                        layer->contentBuffer->setClient(nullptr);
                    contentBuffer->setClient(layer);
                    layer->contentBuffer = contentBuffer;
                    layer->texmapLayer->setContentsLayer(contentBuffer->platformLayer());
                }
            }
        }
        if (layerUpdate.changes & WCLayerChange::RemoteFrame) {
            if (layerUpdate.hostIdentifier) {
                auto platformLayer = WCRemoteFrameHostLayerManager::singleton().acquireRemoteFrameHostLayer(*layerUpdate.hostIdentifier, m_webProcessIdentifier, m_sceneID);
                layer->texmapLayer->setContentsLayer(platformLayer);
            } else if (layer->hostIdentifier)
                layer->texmapLayer->setContentsLayer(nullptr);
            if (layer->hostIdentifier)
                WCRemoteFrameHostLayerManager::singleton().releaseRemoteFrameHostLayer(*layer->hostIdentifier, m_sceneID);
            layer->hostIdentifier = layerUpdate.hostIdentifier;
        }
    }

    if (glGetError() == GL_OUT_OF_MEMORY)
        WCSceneContext::didRunOutOfVideoMemory("page tiles");

    for (auto& scrollingUpdate : update.scrollingLayers) {
        if (auto* layer = m_layers.get(scrollingUpdate.id))
            applyScrollingLayerUpdate(*layer, update.scrollingSequence, scrollingUpdate);
    }

    for (auto id : update.removedLayers)
        m_layers.remove(id);

    auto* rootLayerEntry = update.rootLayer ? m_layers.get(*update.rootLayer) : nullptr;
    if (!rootLayerEntry) {
        MEDIA_TRACE("update without a known root layer ignored");
        return std::nullopt;
    }
    auto rootLayer = &rootLayerEntry->texmapLayer.get();
    rootLayer->applyAnimationsRecursively(MonotonicTime::now());

    if (update.remoteContextHostedIdentifier)
        m_hostedRoots.set(*update.remoteContextHostedIdentifier, HostedRoot { *update.rootLayer, update.viewport });
    else {
        m_lastRootLayer = *update.rootLayer;
        m_lastViewport = update.viewport;
        m_canRecomposite = !m_usesOffscreenRendering;
        m_needsRecomposite = false; // this frame shows the newest video frames and scroll positions
    }

    // Lyra: things that change the picture without a tile update rule out a partial repaint.
    if (damage) {
        if (rootLayer->descendantsOrSelfHaveRunningAnimations())
            damage = std::nullopt;
        for (auto& layer : m_layers.values()) {
            if (!damage)
                break;
            if (layer->hasBackdropFilters || layer->hostIdentifier || (layer->backingStore && layer->backingStore->hasTransientContent()))
                damage = std::nullopt;
        }
    }
    std::optional<WebCore::IntRect> partialRect;
    if (damage) {
        WebCore::IntRect viewportRect { { }, update.viewport };
        auto rect = enclosingIntRect(*damage);
        // Tiles land on whole device pixels (snapped) and filter their edges: cover that.
        rect.inflate(2);
        rect.intersect(viewportRect);
        if (rect.isEmpty()) {
            MEDIA_TRACE_TIME("GPU: nothing changed on screen");
            return std::nullopt;
        }
        // Past half of the window a full present costs about the same.
        if (static_cast<uint64_t>(rect.width()) * rect.height() * 2 <= static_cast<uint64_t>(viewportRect.width()) * viewportRect.height())
            partialRect = rect;
    }

    WebCore::BitmapTexture* surface = nullptr;
    RefPtr<WebCore::BitmapTexture> texture;
    bool showFPS = true;
    bool readPixel = false;
    RefPtr<WebCore::ShareableBitmap> bitmap;

    if (update.remoteContextHostedIdentifier) {
        showFPS = false;
        texture = WebCore::BitmapTexturePool::singleton().acquireTexture(update.viewport, { WebCore::BitmapTexture::Flags::SupportsAlpha });
        surface = texture.get();
    } else if (m_usesOffscreenRendering) {
        readPixel = true;
        texture = WebCore::BitmapTexturePool::singleton().acquireTexture(update.viewport, { WebCore::BitmapTexture::Flags::SupportsAlpha });
        surface = texture.get();
    } else {
        if (m_context->activeSceneID != m_sceneID) {
            MEDIA_TRACE("scene %llu takes the window over from scene %llu", static_cast<unsigned long long>(m_sceneID), static_cast<unsigned long long>(m_context->activeSceneID));
            m_context->activeSceneID = m_sceneID;
        }
        prepareWindow();
        // (the window has just got another size: its new buffers are empty)
        if (m_surfaceSize != m_presentedSurfaceSize)
            partialRect = std::nullopt;
        if (!update.remoteContextHostedIdentifier) {
            if (update.backgroundColor.isVisible())
                m_backgroundColor = update.backgroundColor;
            clearToBackground(partialRect);
        }
    }

    m_textureMapper->beginPainting(WebCore::TextureMapper::FlipY::No, surface);
    if (partialRect)
        m_textureMapper->beginClip(WebCore::TransformationMatrix(), WebCore::FloatRoundedRect(WebCore::FloatRect(*partialRect)));
    rootLayer->paint(*m_textureMapper);
    if (partialRect) {
        static const bool showDamage = [] {
            const char* v = getenv("MYBROWSER_SHOW_DAMAGE");
            return v && *v == '1';
        }();
        if (showDamage)
            m_textureMapper->drawSolidColor(WebCore::FloatRect(*partialRect), WebCore::TransformationMatrix(), WebCore::Color(WebCore::SRGBA<uint8_t> { 255, 0, 0, 48 }), true);
        m_textureMapper->endClip();
        showFPS = false;
    }
    if (!m_usesOffscreenRendering)
        scheduleAnimationFrameIfNeeded();
    else
        WebCore::TextureMapperSparseBackingStore::takeAnimationFrameDelay();
    if (showFPS)
        m_fpsCounter.updateFPSAndDisplay(*m_textureMapper);
    if (readPixel) {
        bitmap = WebCore::ShareableBitmap::create({ update.viewport });
        glReadPixels(0, 0, update.viewport.width(), update.viewport.height(), GL_BGRA, GL_UNSIGNED_BYTE, bitmap->mutableSpan().data());
    }
    m_textureMapper->endPainting();
    WebCore::BitmapTexturePool::singleton().releaseUnusedFramebuffers();

    std::optional<UpdateInfo> result;
    if (update.remoteContextHostedIdentifier)
        showHostedTexture(*update.remoteContextHostedIdentifier, WTF::move(texture));
    else if (m_usesOffscreenRendering) {
        if (auto handle = bitmap->createHandle()) {
            result.emplace();
            result->viewSize = update.viewport;
            result->deviceScaleFactor = 1;
            result->updateScaleFactor = 1;
            WebCore::IntRect viewport = { { }, update.viewport };
            result->updateRectBounds = viewport;
            result->updateRects.append(viewport);
            result->bitmapHandle = WTF::move(*handle);
        }
    } else {
        dumpFrameIfAsked(m_sceneID, update.viewport);
        if (partialRect) {
            MEDIA_TRACE_TIME("GPU: present dirty rect");
            if (!m_context->presentRect(*partialRect, m_surfaceSize.height()))
                m_context->swapBuffers(); // the rest of the buffer still holds the previous frame
            exitIfDeviceLost("present");
        } else {
            MEDIA_TRACE_TIME("GPU: swapBuffers (vsync wait)");
            m_context->swapBuffers();
            exitIfDeviceLost("present");
            didPresentWholeWindow();
        }
    }
    return result;
}

bool WCScene::applyScrollingLayerUpdate(Layer& layer, uint64_t sequence, const WCScrollingLayerUpdate& update)
{
    if (sequence < layer.scrollingSequence)
        return false;
    layer.scrollingSequence = sequence;
    if (update.isBoundsOrigin) {
        if (layer.boundsOrigin == update.point)
            return false;
        layer.boundsOrigin = update.point;
        layer.texmapLayer->setBoundsOrigin(update.point);
        return true;
    }
    if (layer.position == update.point)
        return false;
    layer.position = update.point;
    layer.texmapLayer->setPosition(update.point);
    return true;
}

void WCScene::applyScrollingLayerUpdates(uint64_t sequence, Vector<WCScrollingLayerUpdate>&& updates)
{
    for (auto& update : updates) {
        if (auto* layer = m_layers.get(update.id)) {
            if (applyScrollingLayerUpdate(*layer, sequence, update))
                m_scrollingLayersChanged = true;
        }
    }
    // Several batches may be waiting (the previous frame was still being presented): paint once,
    // after the last of them.
    if (--m_pendingScrollingLayerUpdates)
        return;
    if (!std::exchange(m_scrollingLayersChanged, false))
        return;
    requestRecomposite();
}

// Lyra: placeholders for unpainted tiles pulse and new tiles fade in (TextureMapperSparseBackingStore);
// paint the scene again while they animate.
void WCScene::scheduleAnimationFrameIfNeeded()
{
    auto delay = WebCore::TextureMapperSparseBackingStore::takeAnimationFrameDelay();
    if (!delay || m_animationFrameScheduled)
        return;
    m_animationFrameScheduled = true;
    RunLoop::mainSingleton().dispatchAfter(delay, [sceneID = m_sceneID] {
        remoteGraphicsStreamWorkQueue().dispatch([sceneID] {
            auto* scene = liveScenes().get(sceneID);
            if (!scene)
                return;
            scene->m_animationFrameScheduled = false;
            scene->requestRecomposite();
        });
    });
}

// Lyra: whether this scene may paint the window by itself (see WCSceneContext::activeSceneID).
bool WCScene::ownsWindow() const
{
    return m_context && (!m_context->activeSceneID || m_context->activeSceneID == m_sceneID);
}

bool WCScene::requestRecomposite()
{
    bool canPaint = canRecompositeWindow();
    if (canPaint)
        m_needsRecomposite = true;
    if (m_textureMapper) {
        for (auto& hostedRoot : m_hostedRoots.values()) {
            hostedRoot.needsRecomposite = true;
            canPaint = true;
        }
    }
    if (canPaint)
        scheduleRecomposite();
    return canPaint;
}

bool WCScene::canRecompositeWindow() const
{
    return m_canRecomposite && m_lastRootLayer && m_textureMapper && ownsWindow();
}

void WCScene::scheduleRecomposite()
{
    if (m_recompositeScheduled)
        return;
    m_recompositeScheduled = true;
    remoteGraphicsStreamWorkQueue().dispatch([sceneID = m_sceneID] {
        auto* scene = liveScenes().get(sceneID);
        if (!scene)
            return;
        scene->m_recompositeScheduled = false;
        // The frames first: the window may show them.
        for (auto identifier : copyToVector(scene->m_hostedRoots.keys()))
            scene->recompositeHostedRoot(identifier);
        if (!std::exchange(scene->m_needsRecomposite, false))
            return;
        MEDIA_TRACE_TIME("GPU: coalesced recomposite");
        scene->recomposite();
    });
}

void WCScene::recompositeHostedRoot(WebCore::LayerHostingContextIdentifier identifier)
{
    auto it = m_hostedRoots.find(identifier);
    if (it == m_hostedRoots.end() || !std::exchange(it->value.needsRecomposite, false))
        return;
    auto* root = it->value.rootLayer ? m_layers.get(*it->value.rootLayer) : nullptr;
    if (!root || it->value.viewport.isEmpty()) {
        m_hostedRoots.remove(it);
        return;
    }
    if (!m_context->makeContextCurrent())
        return;
    root->texmapLayer->applyAnimationsRecursively(MonotonicTime::now());
    RefPtr texture = WebCore::BitmapTexturePool::singleton().acquireTexture(it->value.viewport, { WebCore::BitmapTexture::Flags::SupportsAlpha });
    m_textureMapper->beginPainting(WebCore::TextureMapper::FlipY::No, texture.get());
    root->texmapLayer->paint(*m_textureMapper);
    scheduleAnimationFrameIfNeeded();
    m_textureMapper->endPainting();
    WebCore::BitmapTexturePool::singleton().releaseUnusedFramebuffers();
    showHostedTexture(identifier, WTF::move(texture));
}

// The process around the frame does not know that the frame has a new picture, and may have nothing to paint itself.
void WCScene::showHostedTexture(WebCore::LayerHostingContextIdentifier identifier, RefPtr<WebCore::BitmapTexture>&& texture)
{
    for (auto sceneID : WCRemoteFrameHostLayerManager::singleton().updateTexture(identifier, m_webProcessIdentifier, WTF::move(texture))) {
        if (auto* scene = liveScenes().get(sceneID))
            scene->hostedFrameDidChange(identifier);
    }
}

void WCScene::hostedFrameDidChange(WebCore::LayerHostingContextIdentifier identifier)
{
    if (!m_textureMapper)
        return;
    bool needsPaint = false;
    auto* windowRoot = m_lastRootLayer ? m_layers.get(*m_lastRootLayer) : nullptr;
    for (auto& layer : m_layers.values()) {
        if (layer->hostIdentifier != identifier)
            continue;
        auto* root = &layer->texmapLayer->topmostLayer();
        if (windowRoot && root == &windowRoot->texmapLayer.get()) {
            if (canRecompositeWindow())
                m_needsRecomposite = needsPaint = true;
            continue;
        }
        for (auto& hostedRoot : m_hostedRoots.values()) {
            auto* hostedLayer = hostedRoot.rootLayer ? m_layers.get(*hostedRoot.rootLayer) : nullptr;
            if (hostedLayer && root == &hostedLayer->texmapLayer.get())
                hostedRoot.needsRecomposite = needsPaint = true;
        }
    }
    if (needsPaint)
        scheduleRecomposite();
}

// Lyra: the window's buffers keep earlier frames. Where no layer paints (tiles the main thread
// has not painted yet, after a fast scroll on the scrolling thread) they showed through as smears.
// The viewport is the window's, not the page's: they differ for some frames after a resize.
void WCScene::prepareWindow()
{
    m_surfaceSize = m_context->fitSwapChainToWindow();
    if (m_surfaceSize.isEmpty())
        m_surfaceSize = m_lastViewport;
    glViewport(0, 0, m_surfaceSize.width(), m_surfaceSize.height());
}

void WCScene::clearToBackground(std::optional<WebCore::IntRect> rect)
{
    auto [r, g, b, a] = m_backgroundColor.toColorTypeLossy<WebCore::SRGBA<float>>().resolved();
    auto windowColor = m_backgroundColor.toColorTypeLossy<WebCore::SRGBA<uint8_t>>().resolved();
    m_context->setWindowBackground(windowColor.red, windowColor.green, windowColor.blue);
    if (rect) {
        glEnable(GL_SCISSOR_TEST);
        glScissor(rect->x(), m_surfaceSize.height() - rect->maxY(), rect->width(), rect->height());
    } else
        glDisable(GL_SCISSOR_TEST);
    glClearColor(r, g, b, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);
}

bool WCScene::canPresentPartially() const
{
    static const bool disabled = [] {
        const char* v = getenv("MYBROWSER_DISABLE_PARTIAL_PRESENT");
        return v && *v == '1';
    }();
    return !disabled && !m_usesOffscreenRendering && m_context;
}

void WCScene::didPresentWholeWindow()
{
    // The swap chain has new buffers now. DWM may skip this frame for the next one (presenting does
    // not wait for the display), and of a frame with a dirty rect it then takes only the rect: the
    // rest of the window stayed empty after it grew. So frames stay whole for a moment.
    auto clientSize = m_context->clientSize();
    if (m_presentedViewport != m_lastViewport || m_presentedClientSize != clientSize)
        m_wholePresentsUntil = MonotonicTime::now() + 300_ms;
    m_presentedViewport = m_lastViewport;
    m_presentedSurfaceSize = m_surfaceSize;
    m_presentedClientSize = clientSize;
    if (MonotonicTime::now() < m_wholePresentsUntil)
        paintAgainWhenSizeSettles();
}

// The window can grow between drawing a frame and presenting it: the frame then goes to buffers of
// the old size, and a page that does not move sends no other. One more frame follows the last resize.
void WCScene::paintAgainWhenSizeSettles()
{
    if (m_settleFrameScheduled || !m_canRecomposite)
        return;
    m_settleFrameScheduled = true;
    RunLoop::mainSingleton().dispatchAfter(m_wholePresentsUntil - MonotonicTime::now() + 20_ms, [sceneID = m_sceneID] {
        remoteGraphicsStreamWorkQueue().dispatch([sceneID] {
            auto* scene = liveScenes().get(sceneID);
            if (!scene)
                return;
            scene->m_settleFrameScheduled = false;
            if (MonotonicTime::now() < scene->m_wholePresentsUntil)
                scene->paintAgainWhenSizeSettles();
            else
                scene->requestRecomposite();
        });
    });
}

std::optional<WebCore::FloatRect> WCScene::damageForUpdate(const WCUpdateInfo& update)
{
    if (!canPresentPartially() || update.remoteContextHostedIdentifier)
        return std::nullopt;
    // The window must still show this scene's last whole frame, at the same size.
    if (m_context->activeSceneID != m_sceneID || m_presentedViewport.isEmpty() || m_presentedViewport != update.viewport
        || m_presentedClientSize != m_context->clientSize() || m_lastRootLayer != update.rootLayer)
        return std::nullopt;
    if (MonotonicTime::now() < m_wholePresentsUntil)
        return std::nullopt;
    // A video frame or scrolling-thread move is waiting to be shown everywhere.
    if (m_needsRecomposite || m_pendingScrollingLayerUpdates || m_fpsCounter.isActive())
        return std::nullopt;
    if (!update.addedLayers.isEmpty() || !update.removedLayers.isEmpty() || !update.scrollingLayers.isEmpty())
        return std::nullopt;
    if (update.backgroundColor.isVisible() && update.backgroundColor != m_backgroundColor)
        return std::nullopt;

    WebCore::FloatRect damage;
    for (auto& layerUpdate : update.changedLayers) {
        auto* layer = m_layers.get(layerUpdate.id);
        if (!layer)
            return std::nullopt;
        if (!(layerUpdate.changes - OptionSet { WCLayerChange::Background, WCLayerChange::RepaintCount }).isEmpty())
            return std::nullopt;
        if (!(layerUpdate.changes & WCLayerChange::Background))
            continue;
        auto& background = layerUpdate.background;
        // A layer that draws nothing and keeps its color looks the same.
        if (!background.hasBackingStore && !layer->backingStore && background.color == layer->backgroundColor)
            continue;
        if (!background.hasBackingStore || !layer->backingStore || background.backingStoreSize != layer->backingStoreSize)
            return std::nullopt;
        if (background.startsOver)
            return std::nullopt;
        for (auto& tileUpdate : background.tileUpdates) {
            if (tileUpdate.willRemove)
                return std::nullopt;
            auto rect = layer->texmapLayer->rootSurfaceRectForBackingStoreRect(tileUpdate.dirtyRect, layer->backingStoreSize);
            if (!rect)
                return std::nullopt;
            damage.unite(*rect);
        }
    }
    return damage;
}

bool WCScene::recomposite()
{
    if (!m_canRecomposite || !m_lastRootLayer || !m_textureMapper)
        return false;
    if (!ownsWindow()) {
        MEDIA_TRACE("scene %llu: recomposite skipped, the window shows scene %llu", static_cast<unsigned long long>(m_sceneID), static_cast<unsigned long long>(m_context->activeSceneID));
        return false;
    }
    auto* root = m_layers.get(*m_lastRootLayer);
    if (!root || !m_context->makeContextCurrent())
        return false;

    root->texmapLayer->applyAnimationsRecursively(MonotonicTime::now());
    prepareWindow();
    clearToBackground();
    m_textureMapper->beginPainting(WebCore::TextureMapper::FlipY::No, nullptr);
    root->texmapLayer->paint(*m_textureMapper);
    scheduleAnimationFrameIfNeeded();
    m_fpsCounter.updateFPSAndDisplay(*m_textureMapper);
    m_textureMapper->endPainting();
    WebCore::BitmapTexturePool::singleton().releaseUnusedFramebuffers();
    m_context->swapBuffers();
    exitIfDeviceLost("recomposite");
    didPresentWholeWindow();
    return true;
}

} // namespace WebKit

#endif // USE(GRAPHICS_LAYER_WC)
