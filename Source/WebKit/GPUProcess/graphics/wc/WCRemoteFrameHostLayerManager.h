/*
 * Copyright (C) 2023 Sony Interactive Entertainment Inc.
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

#include <WebCore/LayerHostingContextIdentifier.h>
#include <WebCore/ProcessIdentifier.h>
#include <wtf/HashMap.h>
#include <wtf/Vector.h>

namespace WebCore {
class BitmapTexture;
class TextureMapperPlatformLayer;
}

namespace WebKit {

class WCRemoteFrameHostLayerManager {
public:
    static WCRemoteFrameHostLayerManager& singleton();

    // Each acquired layer has to be released. A page that makes its layers again has the new one acquired before
    // the old one is released, so a layer lives until the last release.
    WebCore::TextureMapperPlatformLayer* acquireRemoteFrameHostLayer(WebCore::LayerHostingContextIdentifier, WebCore::ProcessIdentifier, uint64_t sceneID);
    void releaseRemoteFrameHostLayer(WebCore::LayerHostingContextIdentifier, uint64_t sceneID);

    // Returns the scenes that show the frame: they have to be painted again.
    Vector<uint64_t> updateTexture(WebCore::LayerHostingContextIdentifier, WebCore::ProcessIdentifier, RefPtr<WebCore::BitmapTexture>);
    void removeAllLayersForProcess(WebCore::ProcessIdentifier);

private:
    class RemoteFrameHostLayerData;
    HashMap<WebCore::LayerHostingContextIdentifier, std::unique_ptr<RemoteFrameHostLayerData>> m_layers;
};

} // namespace WebKit

#endif // USE(GRAPHICS_LAYER_WC)
