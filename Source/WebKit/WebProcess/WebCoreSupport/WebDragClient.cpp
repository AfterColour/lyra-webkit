/*
 * Copyright (C) 2010-2020 Apple Inc. All rights reserved.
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
#include "WebDragClient.h"

#if ENABLE(DRAG_SUPPORT)

#include "WebPage.h"
#if PLATFORM(WIN)
#include "MessageSenderInlines.h"
#include "WebPageProxyMessages.h"
#include <WebCore/DataTransfer.h>
#include <WebCore/DragData.h>
#include <WebCore/DragItem.h>
#include <WebCore/GraphicsContext.h>
#include <WebCore/Pasteboard.h>
#include <WebCore/ShareableBitmap.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkCanvas.h>
#include <skia/core/SkImage.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END
#endif
#include <wtf/TZoneMallocInlines.h>

namespace WebKit {
using namespace WebCore;

WTF_MAKE_TZONE_ALLOCATED_IMPL(WebDragClient);

void WebDragClient::willPerformDragDestinationAction(DragDestinationAction action, const DragData&)
{
    if (action == DragDestinationAction::Load)
        protect(m_page.get())->willPerformLoadDragDestinationAction();
    else
        protect(m_page.get())->mayPerformUploadDragDestinationAction(); // Upload can happen from a drop event handler, so we should prepare early.
}

void WebDragClient::willPerformDragSourceAction(DragSourceAction, const IntPoint&, DataTransfer&)
{
}

OptionSet<DragSourceAction> WebDragClient::dragSourceActionMaskForPoint(const IntPoint&)
{
    return m_page.get()->allowedDragSourceActions();
}

#if PLATFORM(WIN)
void WebDragClient::startDrag(DragItem item, DataTransfer& dataTransfer, Frame&, const std::optional<NodeIdentifier>&)
{
    RefPtr page = m_page.get();
    if (!page)
        return;
    page->willStartDrag();

    std::optional<ShareableBitmap::Handle> handle;
    IntPoint hotspot;
    if (auto image = item.image.platformImage()) {
        IntSize size { image->width(), image->height() };
        if (RefPtr bitmap = ShareableBitmap::create({ size })) {
            if (auto context = bitmap->createGraphicsContext())
                context->platformContext()->drawImage(image.get(), 0, 0);
            handle = bitmap->createHandle();
        }
        // The image is in device pixels.
        FloatSize offset = item.eventPositionInContentCoordinates - item.dragLocationInContentCoordinates;
        offset.scale(page->deviceScaleFactor());
        hotspot = { clampTo<int>(offset.width(), 0, size.width()), clampTo<int>(offset.height(), 0, size.height()) };
    }

    page->send(Messages::WebPageProxy::StartDrag(dataTransfer.pasteboard().dragDataMap(), dataTransfer.sourceOperationMask(), WTF::move(handle), hotspot));
}
#elif !PLATFORM(COCOA) && !PLATFORM(GTK) && !PLATFORM(WPE)
void WebDragClient::startDrag(DragItem, DataTransfer&, Frame&, const std::optional<NodeIdentifier>&)
{
}
#endif

#if !PLATFORM(COCOA) && !PLATFORM(GTK) && !PLATFORM(WPE)

void WebDragClient::didConcludeEditDrag()
{
}
#endif

} // namespace WebKit

#endif // ENABLE(DRAG_SUPPORT)
