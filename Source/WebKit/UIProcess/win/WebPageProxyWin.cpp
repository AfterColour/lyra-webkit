/*
 * Copyright (C) 2010-2019 Apple Inc. All rights reserved.
 * Copyright (C) 2018 Sony Interactive Entertainment Inc.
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
#include "WebPageProxy.h"

#include "EditorState.h"
#include "NativeWebKeyboardEvent.h"
#include "PageClientImpl.h"
#include "WebPageMessages.h"
#include "WebPageProxyInternals.h"
#include "WebProcessProxy.h"
#include <WebCore/CompositionUnderline.h>
#include <WebCore/SearchPopupMenuDB.h>
#include <WebCore/UserAgent.h>

namespace WebKit {

void WebPageProxy::platformInitialize()
{
}

String WebPageProxy::userAgentForURL(const URL&)
{
    return userAgent();
}

String WebPageProxy::standardUserAgent(const String& applicationNameForUserAgent)
{
    return WebCore::standardUserAgent(applicationNameForUserAgent);
}

void WebPageProxy::saveRecentSearches(IPC::Connection&, const String& name, const Vector<WebCore::RecentSearch>& searchItems)
{
    if (!name)
        return;

    return WebCore::SearchPopupMenuDB::singleton().saveRecentSearches(name, searchItems);
}

void WebPageProxy::loadRecentSearches(IPC::Connection&, const String& name, CompletionHandler<void(Vector<WebCore::RecentSearch>&&)>&& completionHandler)
{
    if (!name)
        return completionHandler({ });

    Vector<WebCore::RecentSearch> searchItems;
    WebCore::SearchPopupMenuDB::singleton().loadRecentSearches(name, searchItems);
    completionHandler(WTF::move(searchItems));
}

void WebPageProxy::didUpdateEditorState(const EditorState&, const EditorState&)
{
    if (RefPtr pageClient = this->pageClient())
        static_cast<PageClientImpl&>(*pageClient).editorStateDidChange();
}

// Whether the first `count` key events in the queue are with the page already, and nothing more
// comes out of them (a key press follows its key down event only when the page did not handle that).
bool WebPageProxy::keyEventsAreSentUpTo(size_t count) const
{
    auto& queue = internals().keyEventQueue;
    count = std::min<size_t>(count, queue.size());
    return !count || (count == 1 && queue.first()->pendingCharEvents().isEmpty());
}

void WebPageProxy::sendAfterPendingKeyEvents(Function<void()>&& send)
{
    if (!hasRunningProcess())
        return;
    size_t keyEventsBefore = internals().keyEventQueue.size();
    internals().pendingInputMethodUpdates.append({ keyEventsBefore, WTF::move(send) });
    sendPendingInputMethodUpdates();
}

void WebPageProxy::sendPendingInputMethodUpdates()
{
    auto& updates = internals().pendingInputMethodUpdates;
    while (!updates.isEmpty() && keyEventsAreSentUpTo(updates.first().keyEventsBefore))
        updates.takeFirst().send();
}

void WebPageProxy::didDiscardComposition()
{
    if (RefPtr pageClient = this->pageClient())
        static_cast<PageClientImpl&>(*pageClient).didDiscardComposition();
}

void WebPageProxy::setComposition(const String& text, Vector<WebCore::CompositionUnderline>&& underlines, uint64_t cursor, uint64_t anchor)
{
    sendAfterPendingKeyEvents([this, text, underlines = WTF::move(underlines), cursor, anchor] {
        Ref process = processContainingFrame(focusedOrMainFrame() ? std::optional(focusedOrMainFrame()->frameID()) : std::nullopt);
        process->send(Messages::WebPage::SetComposition(text, underlines, cursor, anchor), webPageIDInProcess(process));
    });
}

void WebPageProxy::confirmComposition(const String& text)
{
    sendAfterPendingKeyEvents([this, text] {
        Ref process = processContainingFrame(focusedOrMainFrame() ? std::optional(focusedOrMainFrame()->frameID()) : std::nullopt);
        process->send(Messages::WebPage::ConfirmComposition(text), webPageIDInProcess(process));
    });
}

#if USE(GRAPHICS_LAYER_TEXTURE_MAPPER) || USE(GRAPHICS_LAYER_WC)
uint64_t WebPageProxy::viewWidget()
{
    return reinterpret_cast<uint64_t>(static_cast<PageClientImpl&>(*pageClient()).viewWidget());
}
#endif

uint64_t WebPageProxy::compositingWindow()
{
    return reinterpret_cast<uint64_t>(static_cast<PageClientImpl&>(*pageClient()).compositingWindow());
}

void WebPageProxy::compositingWindowDidChange()
{
    uint64_t window = compositingWindow();
    forEachWebContentProcess([window](auto& process, auto pageID) {
        process.send(Messages::WebPage::SetNativeWindowHandle(window), pageID);
    });
}

void WebPageProxy::dispatchPendingCharEvents(const NativeWebKeyboardEvent& keydownEvent)
{
    auto& pendingCharEvents = keydownEvent.pendingCharEvents();
    for (auto& update : internals().pendingInputMethodUpdates)
        update.keyEventsBefore += pendingCharEvents.size();
    for (auto it = pendingCharEvents.rbegin(); it != pendingCharEvents.rend(); it++) {
        Ref nativeKeyPressEvent = NativeWebKeyboardEvent::create(it->hwnd, it->message, it->wParam, it->lParam, { });
        // Allows keypresses generated by the char event to be matched to
        // the originating keydown by its keycode
        nativeKeyPressEvent->setWindowsVirtualKeyCode(keydownEvent.windowsVirtualKeyCode());
        internals().keyEventQueue.prepend(WTF::move(nativeKeyPressEvent));
    }
}

#if ENABLE(POINTER_LOCK)
void WebPageProxy::platformLockPointer()
{
    if (RefPtr pageClient = this->pageClient())
        pageClient->beginPointerLockMouseTracking();
}

void WebPageProxy::platformUnlockPointer()
{
    if (RefPtr pageClient = this->pageClient())
        pageClient->endPointerLockMouseTracking();
}
#endif

} // namespace WebKit
