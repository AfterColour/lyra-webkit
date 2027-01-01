/*
 * Copyright (C) 2010-2019 Apple Inc. All rights reserved.
 * Copyright (C) 2017 Sony Interactive Entertainment Inc.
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

#include "APIObject.h"
#include "PageClientImpl.h"
#include "WKView.h"
#include "WebPageProxy.h"
#include <WebCore/COMPtr.h>
#include <WebCore/DragData.h>
#include <WebCore/ShareableBitmap.h>
#include <WebCore/WindowMessageListener.h>
#include <optional>
#include <wtf/Forward.h>
#include <wtf/RefPtr.h>

namespace WebCore {
class IntSize;
}

namespace WebKit {

class DrawingAreaProxy;
class WebViewDropTarget;

class WebView
    : public API::ObjectImpl<API::Object::Type::View>
    , WebCore::WindowMessageListener {
public:
    static Ref<WebView> create(RECT rect, const API::PageConfiguration& configuration, HWND parentWindow)
    {
        auto webView = adoptRef(*new WebView(rect, configuration, parentWindow));
        webView->initialize();
        return webView;
    }
    ~WebView();

    HWND window() const { return m_window; }
    void setParentWindow(HWND);
    void windowAncestryDidChange();
    WebCore::IntSize viewSize() { return m_viewSize; }
    void setIsInWindow(bool);
    void setIsVisible(bool);
    bool isWindowActive();
    bool isFocused();
    bool isVisible();
    bool isInWindow();
    void setCursor(const WebCore::Cursor&);
    void setOverrideCursor(HCURSOR);
    void setCursorHiddenUntilMouseMoves(bool);
    void setScrollOffsetOnNextResize(const WebCore::IntSize&);
    void initialize();
    void setToolTip(const String&);
    void setUsesOffscreenRendering(bool);
    // Lyra: the page's color appearance (prefers-color-scheme, dark form controls).
    void setUseDarkAppearance(bool);
    // Lyra: a wheel event with exact pixel deltas (device pixels, positive = towards the top/left
    // of the page) at `clientPoint` (device pixels in this window): touchpad gestures.
    void sendPreciseWheelEvent(POINT clientPoint, float deltaX, float deltaY, unsigned modifiers);
    void scalePageAroundPoint(double scale, POINT clientPoint);
    // Lyra: Pointer Lock. The cursor is hidden and kept inside the view, and relative motion comes
    // from Raw Input so it does not stop at the screen edge.
    void beginPointerLock();
    void endPointerLock();

    // Lyra: the page that receives gamepad input, the visible view in the active window (the
    // focused one when there are several, as in a split view).
    static WebPageProxy* pageForGamepadInput();
    bool useDarkAppearance() const { return m_useDarkAppearance; }
    bool usesOffscreenRendering() const;
    // Lyra: the window the GPU process draws the page into: a child covering this view, made
    // again when the GPU process dies (see WebView.cpp).
    HWND compositingWindow();
    void gpuProcessDidExit();

    void setViewNeedsDisplay(const WebCore::Region&);

    WebPageProxy* page() const { return m_page.get(); }

    DrawingAreaProxy* drawingArea() { return page() ? page()->drawingArea() : nullptr; }

    void close();

    // Lyra: input methods (Chinese, Japanese, Korean...).
    void updateInputMethod();
    void discardInputMethodComposition();

    void startDrag(WebCore::DragDataMap&&, OptionSet<WebCore::DragOperation>, RefPtr<WebCore::ShareableBitmap>&& image, WebCore::IntPoint hotspot);

private:
    friend class WebViewDropTarget;
    struct PendingDrag {
        WebCore::DragDataMap data;
        OptionSet<WebCore::DragOperation> operationMask;
        RefPtr<WebCore::ShareableBitmap> image;
        WebCore::IntPoint hotspot;
    };
    void performDrag();
    WebCore::IntPoint clientPointFromScreen(POINT) const;
    WebCore::IntPoint globalPointFromScreen(POINT) const;

    WebView(RECT, const API::PageConfiguration&, HWND parentWindow);

    static bool registerWebViewWindowClass();
    static LRESULT CALLBACK WebViewWndProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK CompositingWindowProc(HWND, UINT, WPARAM, LPARAM);
    LRESULT wndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam);

    LRESULT onMouseEvent(HWND hWnd, UINT message, WPARAM, LPARAM, bool& handled);
    LRESULT onWheelEvent(HWND hWnd, UINT message, WPARAM, LPARAM, bool& handled);
    LRESULT onHorizontalScroll(HWND hWnd, UINT message, WPARAM, LPARAM, bool& handled);
    LRESULT onVerticalScroll(HWND hWnd, UINT message, WPARAM, LPARAM, bool& handled);
    LRESULT onKeyEvent(HWND hWnd, UINT message, WPARAM, LPARAM, bool& handled);
    LRESULT onPaintEvent(HWND hWnd, UINT message, WPARAM, LPARAM, bool& handled);
    LRESULT onPrintClientEvent(HWND hWnd, UINT message, WPARAM, LPARAM, bool& handled);
    LRESULT onSizeEvent(HWND hWnd, UINT message, WPARAM, LPARAM, bool& handled);
    LRESULT onWindowPositionChangedEvent(HWND hWnd, UINT message, WPARAM, LPARAM, bool& handled);
    LRESULT onSetFocusEvent(HWND hWnd, UINT message, WPARAM, LPARAM, bool& handled);
    LRESULT onKillFocusEvent(HWND hWnd, UINT message, WPARAM, LPARAM, bool& handled);
    LRESULT onTimerEvent(HWND hWnd, UINT message, WPARAM, LPARAM, bool& handled);
    LRESULT onShowWindowEvent(HWND hWnd, UINT message, WPARAM, LPARAM, bool& handled);
    LRESULT onSetCursor(HWND hWnd, UINT message, WPARAM, LPARAM, bool& handled);
    LRESULT onMenuCommand(HWND hWnd, UINT message, WPARAM, LPARAM, bool& handled);
    LRESULT onRawInput(HWND hWnd, UINT message, WPARAM, LPARAM, bool& handled);
    void clipCursorToView();
    void finishInputMethodComposition();
    void onInputMethodComposition(LPARAM);
    std::optional<RECT> inputMethodCaretRect() const;
    LRESULT onInputMethodRequest(WPARAM, LPARAM, bool& handled);
    static Vector<WebView*>& allWebViews();

    void paint(HDC, const WebCore::IntRect& dirtyRect);
    void setWasActivatedByMouseEvent(bool flag) { m_wasActivatedByMouseEvent = flag; }

    void updateActiveState();
    void updateActiveStateSoon(HWND = nullptr);

    void initializeToolTipWindow();

    void startTrackingMouseLeave();
    void stopTrackingMouseLeave();

    bool shouldInitializeTrackPointHack();

    void closeInternal();

    HCURSOR cursorToShow() const;
    void updateNativeCursor();

    void updateChildWindowGeometries();

    void didCommitLoadForMainFrame(bool useCustomRepresentation);
    void didFinishLoadingDataForCustomRepresentation(const String& suggestedFilename, std::span<const uint8_t>);
    virtual double customRepresentationZoomFactor();
    virtual void setCustomRepresentationZoomFactor(double);

    virtual void findStringInCustomRepresentation(const String&, FindOptions, unsigned maxMatchCount);
    virtual void countStringMatchesInCustomRepresentation(const String&, FindOptions, unsigned maxMatchCount);

    virtual HWND nativeWindow();

    // WebCore::WindowMessageListener
    virtual void windowReceivedMessage(HWND, UINT message, WPARAM, LPARAM);

    HWND m_window { nullptr };
    HWND m_compositingWindow { nullptr };
    void fillRevealedArea(const RECT& oldRect, const RECT& newRect);
    WebCore::Color pageBackgroundColor();
    WebCore::Color m_lastPageBackgroundColor;
    bool m_willPresentAgain { false };
    size_t m_presentAgainStep { 0 };
    HWND m_topLevelParentWindow { nullptr };
    HWND m_toolTipWindow { nullptr };
    WTF::String m_toolTip;

    WebCore::IntSize m_nextResizeScrollOffset;

    HCURSOR m_lastCursorSet { nullptr };
    HCURSOR m_webCoreCursor { nullptr };
    HCURSOR m_overrideCursor { nullptr };
    bool m_cursorHiddenUntilMouseMoves { false };

    bool m_isInWindow { false };
    bool m_isVisible { false };
    bool m_wasActivatedByMouseEvent { false };
    bool m_trackingMouseLeave { false };
    bool m_isBeingDestroyed { false };
    bool m_usesOffscreenRendering { false };
    bool m_useDarkAppearance { false };

    // Lyra: Pointer Lock state, and the last cursor position used for movementX / movementY.
    bool m_isPointerLocked { false };
    POINT m_pointerLockPoint { }; // Client coordinates where the cursor was when the lock began.
    std::optional<POINT> m_lastRawAbsolutePoint; // For Raw Input devices that report absolute positions.
    std::optional<POINT> m_lastMouseScreenPoint;

    // Lyra: input method state.
    bool m_inputMethodEnabled { true };
    bool m_isComposing { false }; // Between WM_IME_STARTCOMPOSITION and WM_IME_ENDCOMPOSITION.
    bool m_pageHasComposition { false }; // The page shows text that is not confirmed yet.
    int m_systemCaretHeight { 0 }; // 0: there is none.

    COMPtr<WebViewDropTarget> m_dropTarget;
    std::optional<PendingDrag> m_pendingDrag;
    bool m_isDragSource { false };

    const std::unique_ptr<WebKit::PageClientImpl> m_pageClient;
    const RefPtr<WebPageProxy> m_page;
    WebCore::IntSize m_viewSize;
};

} // namespace WebKit

SPECIALIZE_TYPE_TRAITS_BEGIN(WebKit::WebView)
static bool isType(const API::Object& object) { return object.type() == API::Object::Type::View; }
SPECIALIZE_TYPE_TRAITS_END()
