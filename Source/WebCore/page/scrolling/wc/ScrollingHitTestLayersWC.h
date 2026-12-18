/*
 * Copyright (C) 2026 AfterColour Studios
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

#if ENABLE(ASYNC_SCROLLING) && ENABLE(SCROLLING_THREAD) && USE(GRAPHICS_LAYER_WC)

#include <WebCore/EventRegion.h>
#include <WebCore/FloatPoint.h>
#include <WebCore/FloatPoint3D.h>
#include <WebCore/FloatSize.h>
#include <WebCore/PlatformLayerIdentifier.h>
#include <WebCore/ScrollingNodeID.h>
#include <WebCore/TransformationMatrix.h>
#include <wtf/Function.h>
#include <wtf/HashMap.h>
#include <wtf/Lock.h>
#include <wtf/Vector.h>

namespace WebCore {

class ScrollingTree;
class ScrollingTreeNode;
struct ScrollingLayerUpdateWC;

// Lyra: what the scrolling thread needs to know about the layers to find the scroller under the
// mouse. The layers themselves live in the GPU process and their GraphicsLayers belong to the main
// thread, so this keeps a copy of their geometry: the drawing area writes what it commits, the
// scrolling tree writes where it moves them (under the sequence rule of ScrollingLayerSinkWC).
class ScrollingHitTestLayersWC {
public:
    struct Layer {
        WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(Layer);

        Vector<PlatformLayerIdentifier> children;
        Markable<PlatformLayerIdentifier> parent;
        Markable<PlatformLayerIdentifier> mask;
        FloatPoint position;
        FloatPoint boundsOrigin;
        FloatPoint3D anchorPoint { 0.5f, 0.5f, 0 };
        FloatSize size;
        TransformationMatrix transform;
        EventRegion eventRegion;
        Markable<ScrollingNodeID> scrollingNodeID;
        uint64_t scrollingSequence { 0 };
        bool masksToBounds { false };

        FloatRect bounds() const { return { boundsOrigin, size }; }
    };

    // Main thread.
    WEBCORE_EXPORT void update(PlatformLayerIdentifier, NOESCAPE const Function<void(Layer&)>&);
    WEBCORE_EXPORT void setChildren(PlatformLayerIdentifier, const Vector<PlatformLayerIdentifier>&);
    WEBCORE_EXPORT void remove(PlatformLayerIdentifier);

    // Any thread.
    void didMoveLayers(uint64_t sequence, const Vector<ScrollingLayerUpdateWC>&);

    // The scrolling node that scrolls what is at `point` of the root contents layer, or null for
    // the page itself. Called with the scrolling tree locked.
    RefPtr<ScrollingTreeNode> scrollingNodeForPoint(const ScrollingTree&, PlatformLayerIdentifier rootContentsLayer, const FloatPoint&) const;

private:
    struct Hit {
        PlatformLayerIdentifier layerID;
        bool isInteractive; // (its event region has the point)
    };
    void collectLayersAtPoint(Vector<Hit, 16>&, const Layer& parent, const FloatPoint&, unsigned depth) const WTF_REQUIRES_LOCK(m_lock);
    bool isScrolledBy(const ScrollingTree&, ScrollingNodeID, PlatformLayerIdentifier hitLayer) const WTF_REQUIRES_LOCK(m_lock);

    mutable Lock m_lock;
    HashMap<PlatformLayerIdentifier, std::unique_ptr<Layer>> m_layers WTF_GUARDED_BY_LOCK(m_lock);
};

} // namespace WebCore

#endif // ENABLE(ASYNC_SCROLLING) && ENABLE(SCROLLING_THREAD) && USE(GRAPHICS_LAYER_WC)
