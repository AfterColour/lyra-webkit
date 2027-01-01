/*
 * Copyright (C) 2010-2024 Apple Inc. All rights reserved.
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

#include "config.h"
#include "PageClientImpl.h"

#include "APIOpenPanelParameters.h"
#include "DrawingAreaProxyCoordinatedGraphics.h"
#include "WebColorPickerWin.h"
#include "WebContextMenuProxyWin.h"
#include "WebDataListSuggestionsDropdownWin.h"
#include "WebDateTimePickerWin.h"
#include "WebOpenPanelResultListenerProxy.h"
#include "WebPageProxy.h"
#include "WebPopupMenuProxyWin.h"
#include "WebPreferences.h"
#include "WebView.h"
#include <WebCore/DOMPasteAccess.h>
#include <WebCore/LocalizedStrings.h>
#include <WebCore/NotImplemented.h>
#include <WebCore/PasteboardCustomData.h>
#include <WebCore/PlatformPasteboard.h>

#if USE(GRAPHICS_LAYER_WC)
#include "DrawingAreaProxyWC.h"
#endif

namespace WebKit {
using namespace WebCore;

PageClientImpl::PageClientImpl(WebView& view)
    : m_view(view)
{
}

// PageClient's pure virtual functions
Ref<DrawingAreaProxy> PageClientImpl::createDrawingAreaProxy(WebProcessProxy& webProcessProxy)
{
#if USE(GRAPHICS_LAYER_WC)
    if (m_view.page()->preferences().useGPUProcessForWebGLEnabled())
        return DrawingAreaProxyWC::create(*m_view.page(), webProcessProxy);
#endif
    return DrawingAreaProxyCoordinatedGraphics::create(*m_view.page(), webProcessProxy);
}

void PageClientImpl::setViewNeedsDisplay(const WebCore::Region& region)
{
    m_view.setViewNeedsDisplay(region);
}

void PageClientImpl::requestScroll(const WebCore::FloatPoint&, const WebCore::IntPoint&, WebCore::ScrollIsAnimated, WebCore::InterruptScrollAnimation)
{
    notImplemented();
}

WebCore::FloatPoint PageClientImpl::viewScrollPosition()
{
    notImplemented();
    return { };
}

WebCore::IntSize PageClientImpl::viewSize()
{
    return m_view.viewSize();
}

bool PageClientImpl::isViewWindowActive()
{
    return m_view.isWindowActive();
}

bool PageClientImpl::isViewFocused()
{
    return m_view.isFocused();
}

bool PageClientImpl::isActiveViewVisible()
{
    return m_view.isVisible();
}

bool PageClientImpl::isViewInWindow()
{
    return m_view.isInWindow();
}

void PageClientImpl::PageClientImpl::processDidExit()
{
    notImplemented();
}

void PageClientImpl::didRelaunchProcess()
{
    notImplemented();
}

void PageClientImpl::toolTipChanged(const String&, const String& newToolTip)
{
    m_view.setToolTip(newToolTip);
}

void PageClientImpl::setCursor(const WebCore::Cursor& cursor)
{
    m_view.setCursor(cursor);
}

void PageClientImpl::setCursorHiddenUntilMouseMoves(bool hiddenUntilMouseMoves)
{
    m_view.setCursorHiddenUntilMouseMoves(hiddenUntilMouseMoves);
}

#if ENABLE(POINTER_LOCK)
void PageClientImpl::beginPointerLockMouseTracking()
{
    m_view.beginPointerLock();
}

void PageClientImpl::endPointerLockMouseTracking()
{
    m_view.endPointerLock();
}
#endif

void PageClientImpl::registerEditCommand(Ref<WebEditCommandProxy>&& command, UndoOrRedo undoOrRedo)
{
    m_undoController.registerEditCommand(WTF::move(command), undoOrRedo);
}

void PageClientImpl::clearAllEditCommands()
{
    m_undoController.clearAllEditCommands();
}

bool PageClientImpl::canUndoRedo(UndoOrRedo undoOrRedo)
{
    return m_undoController.canUndoRedo(undoOrRedo);
}

void PageClientImpl::executeUndoRedo(UndoOrRedo undoOrRedo)
{
    m_undoController.executeUndoRedo(undoOrRedo);
}

FloatRect PageClientImpl::convertToDeviceSpace(const FloatRect& viewRect)
{
    notImplemented();
    return viewRect;
}

FloatRect PageClientImpl::convertToUserSpace(const FloatRect& viewRect)
{
    notImplemented();
    return viewRect;
}

IntPoint PageClientImpl::screenToRootView(const IntPoint& point)
{
    return IntPoint();
}

IntPoint PageClientImpl::rootViewToScreen(const IntPoint& point)
{
    return IntPoint();
}

IntRect PageClientImpl::rootViewToScreen(const IntRect& rect)
{
    return IntRect();
}

WebCore::IntPoint PageClientImpl::accessibilityScreenToRootView(const WebCore::IntPoint& point)
{
    return screenToRootView(point);
}

WebCore::IntRect PageClientImpl::rootViewToAccessibilityScreen(const WebCore::IntRect& rect)    
{
    return rootViewToScreen(rect);
}

void PageClientImpl::doneWithKeyEvent(const NativeWebKeyboardEvent& event, bool wasEventHandled)
{
    notImplemented();
}

RefPtr<WebPopupMenuProxy> PageClientImpl::createPopupMenuProxy(WebPageProxy& page)
{
    return WebPopupMenuProxyWin::create(&m_view, page.popupMenuClient());
}

RefPtr<WebColorPicker> PageClientImpl::createColorPicker(WebPageProxy& page, const WebCore::Color& initialColor, ColorControlSupportsAlpha supportsAlpha, Vector<WebCore::Color>&& suggestions, std::optional<WebCore::FrameIdentifier> frameID)
{
    return WebColorPickerWin::create(m_view, page, initialColor, supportsAlpha, WTF::move(suggestions), frameID);
}

RefPtr<WebDataListSuggestionsDropdown> PageClientImpl::createDataListSuggestionsDropdown(WebPageProxy& page)
{
    return WebDataListSuggestionsDropdownWin::create(m_view, page);
}

RefPtr<WebDateTimePicker> PageClientImpl::createDateTimePicker(WebPageProxy& page)
{
    return WebDateTimePickerWin::create(m_view, page);
}

#if ENABLE(CONTEXT_MENUS)
Ref<WebContextMenuProxy> PageClientImpl::createContextMenuProxy(WebPageProxy& page, FrameInfoData&& frameInfo, ContextMenuContextData&& context, const UserData& userData)
{
    return WebContextMenuProxyWin::create(page, WTF::move(frameInfo), WTF::move(context), userData);
}
#endif

void PageClientImpl::enterAcceleratedCompositingMode(const LayerTreeContext& layerTreeContext)
{
    notImplemented();
}

void PageClientImpl::exitAcceleratedCompositingMode()
{
    notImplemented();
}

void PageClientImpl::updateAcceleratedCompositingMode(const LayerTreeContext& layerTreeContext)
{
    notImplemented();
}

void PageClientImpl::pageClosed()
{
    notImplemented();
}

void PageClientImpl::preferencesDidChange()
{
    notImplemented();
}

#if ENABLE(DRAG_SUPPORT)
void PageClientImpl::startDrag(HashMap<unsigned, Vector<String>>&& dragDataMap, OptionSet<DragOperation> operationMask, RefPtr<ShareableBitmap>&& image, IntPoint hotspot)
{
    m_view.startDrag(WTF::move(dragDataMap), operationMask, WTF::move(image), hotspot);
}
#endif

bool PageClientImpl::handleRunOpenPanel(const WebPageProxy&, const WebFrameProxy&, const FrameInfoData&, API::OpenPanelParameters& parameters, WebOpenPanelResultListenerProxy& listener)
{
    HWND viewWindow = viewWidget();
    if (!IsWindow(viewWindow))
        return false;

    // When you call GetOpenFileName, if the size of the buffer is too small,
    // MSDN says that the first two bytes of the buffer contain the required size for the file selection, in bytes or characters
    // So we can assume the required size can't be more than the maximum value for a short.
    constexpr size_t maxFilePathsListSize = USHRT_MAX;

    bool isAllowMultipleFiles = parameters.allowMultipleFiles();
    Vector<wchar_t> fileBuffer(isAllowMultipleFiles ? maxFilePathsListSize : MAX_PATH);

    OPENFILENAME ofn { };

    // Need to zero out the first char of fileBuffer so GetOpenFileName doesn't think it's an initialization string
    fileBuffer[0] = L'\0';

    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = viewWindow;
    ofn.lpstrFile = fileBuffer.mutableSpan().data();
    ofn.nMaxFile = fileBuffer.size();
    ofn.lpstrTitle = L"Upload";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_EXPLORER;
    if (isAllowMultipleFiles)
        ofn.Flags |= OFN_ALLOWMULTISELECT;

    if (GetOpenFileName(&ofn)) {
        Vector<String> fileList;
        auto p = fileBuffer.span().data();
        auto length = wcslen(p);
        auto firstValue = String(p, length);

        // The value set in the buffer depends on whether one or more files are actually selected, regardless of the OFN_ALLOWMULTISELECT flag.
        // The number of selected files cannot be determined by the flags, so check the character at address nOffsetFile - 1.
        // This character is the path separator if only one file is selected, or the null character if multiple files are selected.
        if (!*(p + ofn.nFileOffset - 1)) {
            // If multiple files are selected, the first value is the directory name, the second and subsequent values are the file names.
            p += length + 1;
            while (*p) {
                length = wcslen(p);
                String fileName(p, length);
                fileList.append(FileSystem::pathByAppendingComponent(firstValue, WTF::move(fileName)));
                p += length + 1;
            }
        } else
            // If only one file is selected, one full path string is set in the buffer.
            fileList.append(WTF::move(firstValue));

        ASSERT(fileList.size());
        listener.chooseFiles(fileList);
        return true;
    }
    // FIXME: Show some sort of error if too many files are selected and the buffer is too small. For now, this will fail silently.
    return false;
}

void PageClientImpl::editorStateDidChange()
{
    m_view.updateInputMethod();
}

void PageClientImpl::didDiscardComposition()
{
    m_view.discardInputMethodComposition();
}

void PageClientImpl::didChangeContentSize(const IntSize& size)
{
    notImplemented();
}

void PageClientImpl::didCommitLoadForMainFrame(const String& /* mimeType */, bool /* useCustomContentProvider */ )
{
    notImplemented();
}

#if ENABLE(FULLSCREEN_API)
WebFullScreenManagerProxyClient& PageClientImpl::fullScreenManagerProxyClient()
{
    return *this;
}

void PageClientImpl::setFullScreenClientForTesting(std::unique_ptr<WebFullScreenManagerProxyClient>&&)
{
}

static UINT fullScreenWindowMessage()
{
    static UINT message = ::RegisterWindowMessageW(L"WebKitFullScreen");
    return message;
}

void PageClientImpl::enterFullScreenWindow()
{
    HWND view = m_view.window();
    HWND root = ::GetAncestor(view, GA_ROOT);
    if (!root || root == view)
        return;

    m_applicationHandlesFullScreen = ::SendMessageW(root, fullScreenWindowMessage(), TRUE, reinterpret_cast<LPARAM>(view));
    if (m_applicationHandlesFullScreen)
        return;

    m_savedRootStyle = ::GetWindowLongPtrW(root, GWL_STYLE);
    m_savedRootExStyle = ::GetWindowLongPtrW(root, GWL_EXSTYLE);
    m_savedRootPlacement.length = sizeof(m_savedRootPlacement);
    ::GetWindowPlacement(root, &m_savedRootPlacement);
    ::GetWindowRect(view, &m_savedViewRect);
    ::MapWindowPoints(nullptr, root, reinterpret_cast<POINT*>(&m_savedViewRect), 2);

    MONITORINFO monitor { sizeof(MONITORINFO) };
    ::GetMonitorInfoW(::MonitorFromWindow(root, MONITOR_DEFAULTTONEAREST), &monitor);
    const RECT& screen = monitor.rcMonitor;
    ::SetWindowLongPtrW(root, GWL_STYLE, (m_savedRootStyle & ~WS_OVERLAPPEDWINDOW) | WS_POPUP);
    ::SetWindowLongPtrW(root, GWL_EXSTYLE, m_savedRootExStyle & ~(WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE));
    ::SetWindowPos(root, HWND_TOP, screen.left, screen.top, screen.right - screen.left, screen.bottom - screen.top, SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
    // After the root window's own layout ran for the new size: the view covers the whole client area.
    ::SetWindowPos(view, HWND_TOP, 0, 0, screen.right - screen.left, screen.bottom - screen.top, 0);
}

void PageClientImpl::exitFullScreenWindow()
{
    HWND view = m_view.window();
    HWND root = ::GetAncestor(view, GA_ROOT);
    if (!root || root == view)
        return;

    if (m_applicationHandlesFullScreen) {
        ::SendMessageW(root, fullScreenWindowMessage(), FALSE, reinterpret_cast<LPARAM>(view));
        return;
    }

    ::SetWindowLongPtrW(root, GWL_STYLE, m_savedRootStyle);
    ::SetWindowLongPtrW(root, GWL_EXSTYLE, m_savedRootExStyle);
    ::SetWindowPlacement(root, &m_savedRootPlacement);
    ::SetWindowPos(root, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    ::SetWindowPos(view, nullptr, m_savedViewRect.left, m_savedViewRect.top,
        m_savedViewRect.right - m_savedViewRect.left, m_savedViewRect.bottom - m_savedViewRect.top, SWP_NOZORDER);
}

void PageClientImpl::closeFullScreenManager()
{
    if (std::exchange(m_isFullScreen, false))
        exitFullScreenWindow();
}

bool PageClientImpl::isFullScreen()
{
    return m_isFullScreen;
}

void PageClientImpl::enterFullScreen(FloatSize, CompletionHandler<void(bool)>&& completionHandler)
{
    if (!m_isFullScreen) {
        m_isFullScreen = true;
        enterFullScreenWindow();
    }
    completionHandler(true);
}

void PageClientImpl::exitFullScreen(CompletionHandler<void()>&& completionHandler)
{
    if (std::exchange(m_isFullScreen, false))
        exitFullScreenWindow();
    completionHandler();
}

void PageClientImpl::beganEnterFullScreen(const IntRect& /* initialFrame */, const IntRect& /* finalFrame */, CompletionHandler<void(bool)>&& completionHandler)
{
    // No animation: the window already has its fullscreen size.
    completionHandler(true);
}

void PageClientImpl::beganExitFullScreen(const IntRect& /* initialFrame */, const IntRect& /* finalFrame */, CompletionHandler<void()>&& completionHandler)
{
    completionHandler();
}
#endif // ENABLE(FULLSCREEN_API)

#if ENABLE(TOUCH_EVENTS)
void PageClientImpl::doneWithTouchEvent(const WebTouchEvent& event, bool wasEventHandled)
{
    notImplemented();
}
#endif // ENABLE(TOUCH_EVENTS)

void PageClientImpl::wheelEventWasNotHandledByWebCore(const NativeWebWheelEvent& event)
{
    notImplemented();
}

void PageClientImpl::didFinishLoadingDataForCustomContentProvider(const String&, std::span<const uint8_t>)
{
    notImplemented();
}

void PageClientImpl::navigationGestureDidBegin()
{
    notImplemented();
}

void PageClientImpl::navigationGestureWillEnd(bool, WebBackForwardListItem&)
{
    notImplemented();
}

void PageClientImpl::navigationGestureDidEnd(bool, WebBackForwardListItem&)
{
    notImplemented();
}

void PageClientImpl::navigationGestureDidEnd()
{
    notImplemented();
}

void PageClientImpl::willRecordNavigationSnapshot(WebBackForwardListItem&)
{
    notImplemented();
}

void PageClientImpl::didRemoveNavigationGestureSnapshot()
{
    notImplemented();
}

void PageClientImpl::didFirstVisuallyNonEmptyLayoutForMainFrame()
{
    notImplemented();
}

void PageClientImpl::didFinishNavigation(API::Navigation*)
{
    notImplemented();
}

void PageClientImpl::didSameDocumentNavigationForMainFrame(SameDocumentNavigationType)
{
    notImplemented();
}

#if USE(GRAPHICS_LAYER_WC)
bool PageClientImpl::usesOffscreenRendering() const
{
    return m_view.usesOffscreenRendering();
}
#endif

void PageClientImpl::didChangeBackgroundColor()
{
    notImplemented();
}

void PageClientImpl::isPlayingAudioWillChange()
{
    notImplemented();
}

void PageClientImpl::isPlayingAudioDidChange()
{
    notImplemented();
}

bool PageClientImpl::effectiveAppearanceIsDark() const
{
    return m_view.useDarkAppearance();
}

void PageClientImpl::refView()
{
    notImplemented();
}

void PageClientImpl::derefView()
{
    notImplemented();
}

HWND PageClientImpl::viewWidget()
{
    return m_view.window();
}

HWND PageClientImpl::compositingWindow()
{
    return m_view.compositingWindow();
}

#if ENABLE(GPU_PROCESS)
void PageClientImpl::gpuProcessDidExit()
{
    m_view.gpuProcessDidExit();
}
#endif

void PageClientImpl::requestDOMPasteAccess(WebCore::DOMPasteAccessCategory, WebCore::DOMPasteRequiresInteraction requiresInteraction, WebCore::FrameIdentifier, const IntRect&, const String& originIdentifier, CompletionHandler<void(WebCore::DOMPasteAccessResponse)>&& completionHandler)
{
    // Reading back what the same origin just wrote needs no permission.
    if (requiresInteraction == WebCore::DOMPasteRequiresInteraction::No) {
        auto customData = WebCore::PlatformPasteboard(emptyString()).readCustomData();
        if (customData && customData->origin() == originIdentifier) {
            completionHandler(WebCore::DOMPasteAccessResponse::GrantedForGesture);
            return;
        }
    }

    // FIXME: Ask the embedder for permission rather than denying outright.
    completionHandler(WebCore::DOMPasteAccessResponse::DeniedForGesture);
}

} // namespace WebKit
