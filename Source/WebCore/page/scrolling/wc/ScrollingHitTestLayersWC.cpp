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

#include "config.h"
#include "ScrollingHitTestLayersWC.h"

#if ENABLE(ASYNC_SCROLLING) && ENABLE(SCROLLING_THREAD) && USE(GRAPHICS_LAYER_WC)

#include "ScrollingLayerSinkWC.h"
#include "ScrollingTree.h"
#include "ScrollingTreeOverflowScrollProxyNode.h"
#include "ScrollingTreePositionedNode.h"
#include "ScrollingTreeScrollingNode.h"

namespace WebCore {

void ScrollingHitTestLayersWC::update(PlatformLayerIdentifier layerID, NOESCAPE const Function<void(Layer&)>& change)
{
    Locker locker { m_lock };
    auto& layer = m_layers.ensure(layerID, [] {
        return makeUnique<Layer>();
    }).iterator->value;
    change(*layer);
}

void ScrollingHitTestLayersWC::setChildren(PlatformLayerIdentifier layerID, const Vector<PlatformLayerIdentifier>& children)
{
    Locker locker { m_lock };
    auto ensureLayer = [&](PlatformLayerIdentifier id) -> Layer& {
        assertIsHeld(m_lock);
        return *m_layers.ensure(id, [] {
            return makeUnique<Layer>();
        }).iterator->value;
    };
    for (auto child : ensureLayer(layerID).children) {
        if (auto* childLayer = m_layers.get(child); childLayer && childLayer->parent == layerID)
            childLayer->parent = std::nullopt;
    }
    for (auto child : children)
        ensureLayer(child).parent = layerID;
    ensureLayer(layerID).children = children;
}

void ScrollingHitTestLayersWC::remove(PlatformLayerIdentifier layerID)
{
    Locker locker { m_lock };
    m_layers.remove(layerID);
}

void ScrollingHitTestLayersWC::didMoveLayers(uint64_t sequence, const Vector<ScrollingLayerUpdateWC>& updates)
{
    Locker locker { m_lock };
    for (auto& update : updates) {
        auto* layer = m_layers.get(update.layerID);
        if (!layer || sequence < layer->scrollingSequence)
            continue;
        layer->scrollingSequence = sequence;
        if (update.isBoundsOrigin)
            layer->boundsOrigin = update.point;
        else
            layer->position = update.point;
    }
}

void ScrollingHitTestLayersWC::collectLayersAtPoint(Vector<Hit, 16>& hits, const Layer& parent, const FloatPoint& point, unsigned depth) const
{
    if (depth > 512)
        return;
    if (parent.masksToBounds && !parent.bounds().contains(point))
        return;
    if (parent.mask) {
        if (auto* mask = m_layers.get(*parent.mask); mask && !mask->bounds().contains(point))
            return;
    }

    for (auto childID : parent.children) {
        auto* layer = m_layers.get(childID);
        if (!layer)
            continue;

        float originX = layer->anchorPoint.x() * layer->size.width();
        float originY = layer->anchorPoint.y() * layer->size.height();
        FloatPoint pointInLayer;
        if (layer->transform.isIdentity())
            pointInLayer = point - toFloatSize(layer->position);
        else {
            auto inverse = TransformationMatrix()
                .translate3d(originX + layer->position.x(), originY + layer->position.y(), layer->anchorPoint.z())
                .multiply(layer->transform)
                .translate3d(-originX, -originY, -layer->anchorPoint.z())
                .inverse();
            if (!inverse)
                continue;
            pointInLayer = inverse->projectPoint(point);
        }
        // The layer's bounds start at its bounds origin, which is where it is scrolled to; its
        // children are placed in those coordinates.
        pointInLayer.moveBy(layer->boundsOrigin);

        if (layer->bounds().contains(pointInLayer)) {
            // The event region was made without the scroll position.
            bool isInteractive = layer->eventRegion.contains(roundedIntPoint(pointInLayer - toFloatSize(layer->boundsOrigin)));
            if (isInteractive || layer->scrollingNodeID)
                hits.append({ childID, isInteractive });
        }

        if (!layer->children.isEmpty())
            collectLayersAtPoint(hits, *layer, pointInLayer, depth + 1);
    }
}

bool ScrollingHitTestLayersWC::isScrolledBy(const ScrollingTree& tree, ScrollingNodeID scrollingNodeID, PlatformLayerIdentifier hitLayer) const
{
    Markable<PlatformLayerIdentifier> layerID = hitLayer;
    for (unsigned depth = 0; layerID && depth < 512; ++depth) {
        auto* layer = m_layers.get(*layerID);
        if (!layer)
            return false;
        if (layer->scrollingNodeID) {
            if (*layer->scrollingNodeID == scrollingNodeID)
                return true;
            RefPtr scrollingNode = tree.nodeForID(*layer->scrollingNodeID);
            if (RefPtr proxyNode = dynamicDowncast<ScrollingTreeOverflowScrollProxyNode>(scrollingNode)) {
                if (proxyNode->overflowScrollingNodeID() == scrollingNodeID)
                    return true;
            }
            if (RefPtr positionedNode = dynamicDowncast<ScrollingTreePositionedNode>(scrollingNode)) {
                if (positionedNode->relatedOverflowScrollingNodes().contains(scrollingNodeID))
                    return false;
            }
        }
        layerID = layer->parent;
    }
    return false;
}

// As ScrollingTreeCoordinated::scrollingNodeForPoint().
RefPtr<ScrollingTreeNode> ScrollingHitTestLayersWC::scrollingNodeForPoint(const ScrollingTree& tree, PlatformLayerIdentifier rootContentsLayer, const FloatPoint& point) const
{
    Locker locker { m_lock };
    auto* root = m_layers.get(rootContentsLayer);
    if (!root)
        return nullptr;

    Vector<Hit, 16> hits;
    collectLayersAtPoint(hits, *root, point, 0);
    hits.reverse(); // front to back

    Markable<PlatformLayerIdentifier> frontmostInteractiveLayer;
    auto scrollingNodeForLayer = [&](PlatformLayerIdentifier layerID) -> RefPtr<ScrollingTreeNode> {
        assertIsHeld(m_lock);
        auto* layer = m_layers.get(layerID);
        if (!layer || !layer->scrollingNodeID)
            return nullptr;
        RefPtr scrollingNode = tree.nodeForID(*layer->scrollingNodeID);
        if (!is<ScrollingTreeScrollingNode>(scrollingNode))
            return nullptr;
        return isScrolledBy(tree, *layer->scrollingNodeID, *frontmostInteractiveLayer) ? scrollingNode : nullptr;
    };

    for (size_t i = 0; i < hits.size(); ++i) {
        if (!hits[i].isInteractive)
            continue;
        if (!frontmostInteractiveLayer)
            frontmostInteractiveLayer = hits[i].layerID;
        if (RefPtr node = scrollingNodeForLayer(hits[i].layerID))
            return node;
        // The layer may be scrolled by one further back that takes no events itself.
        for (size_t j = i + 1; j < hits.size(); ++j) {
            if (RefPtr node = scrollingNodeForLayer(hits[j].layerID))
                return node;
        }
    }
    return nullptr;
}

} // namespace WebCore

#endif // ENABLE(ASYNC_SCROLLING) && ENABLE(SCROLLING_THREAD) && USE(GRAPHICS_LAYER_WC)
