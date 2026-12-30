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

#pragma once

#if USE(GRAPHICS_LAYER_WC)

#include <WebCore/IntRect.h>
#include <wtf/TZoneMalloc.h>

namespace WebCore {
class GLContext;
class TextureMapper;
}

namespace WebKit {

class WCSceneContext {
    WTF_MAKE_TZONE_ALLOCATED(WCSceneContext);
public:
    explicit WCSceneContext(uint64_t nativeWindow);
    ~WCSceneContext();

    bool makeContextCurrent();
    std::unique_ptr<WebCore::TextureMapper> createTextureMapper();
    // Something was not painted because the graphics card ran out of memory. A new GPU process starts
    // with none in use, and every page draws again.
    static void didRunOutOfVideoMemory(const char* where);

    void swapBuffers();
    // Lyra: presents only `rect` (window coordinates, top-left origin; the window is `height`
    // pixels high). The rest of the window keeps the previous frame: ANGLE draws into one
    // offscreen texture that it keeps between frames, copies the rect to the swap chain and
    // presents it as a dirty rect, so DWM recomposes only that part. False if not supported.
    bool presentRect(const WebCore::IntRect&, int height);
    // The window's client size, which the swap chain follows.
    WebCore::IntSize clientSize() const;
    // Lyra: ANGLE gives the window's swap chain a new size only after a frame was presented, so
    // the first frame after a resize would be shown at the old size (a stale strip where the window
    // grew). With the context current, resizes it now and returns its size. It is the viewport to draw
    // with: content of another size (the page has not followed the window yet) then starts at the top
    // left all the same. Empty if there is no window.
    WebCore::IntSize fitSwapChainToWindow();
    // The color around a frame that is smaller than the window; for the frames presented next.
    void setWindowBackground(uint8_t red, uint8_t green, uint8_t blue);

    // Lyra: the scene that last painted this window for a layer tree update from its web process.
    // After a navigation to another web process the old page's scene stays alive for a while; it
    // must not paint the window on its own any more (recomposites for unpainted-tile placeholders,
    // video frames or scrolling), or the two pages take turns on screen. Scene thread only.
    uint64_t activeSceneID { 0 };

private:
    const std::unique_ptr<WebCore::GLContext> m_glContext;
    const uint64_t m_nativeWindow;
};

} // namespace WebKit

#endif // USE(GRAPHICS_LAYER_WC)
