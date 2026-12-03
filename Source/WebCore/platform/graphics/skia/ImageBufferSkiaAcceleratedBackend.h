/*
 * Copyright (C) 2024, 2025 Igalia S.L.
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
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL APPLE INC. OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#pragma once

#if USE(SKIA)
#include "ImageBuffer.h"
#include "ImageBufferSkiaSurfaceBackend.h"

WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkPictureRecorder.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END

#include <wtf/Function.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/Threading.h>

class GrDirectContext;

namespace WebCore {

class GraphicsContextSkia;
class SkiaSwitchableCanvas;

class ImageBufferSkiaAcceleratedBackend final : public ImageBufferSkiaSurfaceBackend {
    WTF_MAKE_TZONE_ALLOCATED(ImageBufferSkiaAcceleratedBackend);
    WTF_MAKE_NONCOPYABLE(ImageBufferSkiaAcceleratedBackend);
public:
    // Exported for the GPU process' RemoteRenderingBackend (Windows, MyBrowser).
    WEBCORE_EXPORT static std::unique_ptr<ImageBufferSkiaAcceleratedBackend> create(const ImageBufferParameters&, const ImageBufferCreationContext&);
    static std::unique_ptr<ImageBufferSkiaAcceleratedBackend> create(const ImageBufferParameters&, const ImageBufferCreationContext&, sk_sp<SkSurface>&&);
    WEBCORE_EXPORT ~ImageBufferSkiaAcceleratedBackend();

    // A buffer in flight between rendering backends can be dropped on any thread, but its surface
    // may only be released on the thread of its GrContext.
    using SurfaceReleaseDispatcher = void (*)(Function<void()>&&);
    WEBCORE_EXPORT static void setSurfaceReleaseDispatcher(SurfaceReleaseDispatcher);

    RenderingMode renderingMode() const final { return RenderingMode::Accelerated; }

private:
    ImageBufferSkiaAcceleratedBackend(const ImageBufferParameters&, sk_sp<SkSurface>&&);

    GraphicsContext& context() final;
    void releaseGraphicsContext() final;
    bool hasGraphicsContext() const final { return m_canvasRecordingContext || ImageBufferSkiaSurfaceBackend::hasGraphicsContext(); }
    void flushContext() final;
    void prepareForDisplay() final;

    RefPtr<NativeImage> copyNativeImage() final;
    RefPtr<NativeImage> createNativeImageReference() final;

    void getPixelBuffer(const IntRect&, PixelBuffer&) final;
    void putPixelBuffer(const PixelBufferSourceView&, const IntRect& srcRect, const IntPoint& destPoint, AlphaPremultiplication destFormat) final;

    GrDirectContext* grContext() const;
    void replayCanvasRecordingContextIfNeeded();
    void ensureCanvasRecordingContext();

#if USE(COORDINATED_GRAPHICS)
    RefPtr<GraphicsLayerContentsDisplayDelegate> layerContentsDisplayDelegate() final;

    const RefPtr<GraphicsLayerContentsDisplayDelegate> m_layerContentsDisplayDelegate;
#endif

    const Ref<Thread> m_thread;
    bool m_hasActiveRecording : 1 { false };
    SkPictureRecorder m_pictureRecorder;
    std::unique_ptr<SkiaSwitchableCanvas> m_switchableCanvas;
    std::unique_ptr<GraphicsContextSkia> m_canvasRecordingContext;
};

} // namespace WebCore

#endif // USE(SKIA)
