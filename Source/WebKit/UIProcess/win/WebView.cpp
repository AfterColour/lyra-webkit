/*
 * Copyright (C) 2010 Apple Inc. All rights reserved.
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
#include "WebView.h"

#include "APIPageConfiguration.h"
#include "DrawingAreaProxyCoordinatedGraphics.h"
#include "EditorState.h"
#include "GPUProcessMessages.h"
#include "GPUProcessProxy.h"
#include "Logging.h"
#include "NativeWebKeyboardEvent.h"
#include "NativeWebMouseEvent.h"
#include "NativeWebWheelEvent.h"
#include "PickerWindowWin.h"
#include "WKAPICast.h"
#include "WebContextMenuProxyWin.h"
#include "WebEditCommandProxy.h"
#include "WebEventFactory.h"
#include "WebKitDLL.h"
#include "WebPageGroup.h"
#include "WebPageProxy.h"
#include "UIGamepadProvider.h"
#include "WebProcessPool.h"
#include <WebCore/BitmapInfo.h>
#include <WebCore/CompositionUnderline.h>
#include <WebCore/Cursor.h>
#include <WebCore/Document.h>
#include <WebCore/Editor.h>
#include <WebCore/FloatRect.h>
#include <WebCore/GDIUtilities.h>
#include <WebCore/HWndDC.h>
#include <WebCore/IntRect.h>
#include <WebCore/NotImplemented.h>
#include <WebCore/Region.h>
#include <WebCore/WindowMessageBroadcaster.h>
#include <array>
#include <commctrl.h>
#include <imm.h>
#include <shlobj.h>
#include <wtf/FileSystem.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/SoftLinking.h>
#include <wtf/text/StringBuffer.h>
#include <wtf/text/StringBuilder.h>
#include <wtf/text/WTFString.h>

#if ENABLE(REMOTE_INSPECTOR)
#include "RemoteInspectorProtocolHandler.h"
#endif

#if USE(CAIRO)
#include <WebCore/CairoUtilities.h>
#include <cairo-win32.h>
#include <cairo.h>
#endif

#if USE(SKIA)
#include <WebCore/BitmapInfo.h>
#include <skia/core/SkCanvas.h>
#endif

#if USE(GRAPHICS_LAYER_WC)
#include "DrawingAreaProxyWC.h"
#endif

namespace WebKit {
using namespace WebCore;

static const LPCWSTR kWebKit2WebViewWindowClassName = L"WebKit2WebViewWindowClass";
static const LPCWSTR kWebKit2CompositingWindowClassName = L"WebKit2CompositingWindowClass";

static const int kMaxToolTipWidth = 250;

enum {
    UpdateActiveStateTimer = 1,
};

// Runs the drag a page started. DoDragDrop() has its own message loop, so it is not run while a message of the web process is dispatched.
static constexpr UINT performDragMessage = WM_APP + 0x3A1;

static OptionSet<DragOperation> dragOperationsFromEffect(DWORD effect)
{
    OptionSet<DragOperation> operations;
    if (effect & DROPEFFECT_COPY)
        operations.add(DragOperation::Copy);
    if (effect & DROPEFFECT_LINK)
        operations.add(DragOperation::Link);
    if (effect & DROPEFFECT_MOVE)
        operations.add({ DragOperation::Move, DragOperation::Generic });
    return operations;
}

static DWORD effectFromDragOperations(OptionSet<DragOperation> operations)
{
    DWORD effect = DROPEFFECT_NONE;
    if (operations.contains(DragOperation::Copy))
        effect |= DROPEFFECT_COPY;
    if (operations.contains(DragOperation::Link))
        effect |= DROPEFFECT_LINK;
    if (operations.containsAny({ DragOperation::Move, DragOperation::Generic }))
        effect |= DROPEFFECT_MOVE;
    return effect;
}

// What is dragged over the page: gives it the data, and lets the application have the files that the page does not take.
class WebViewDropTarget final : public IDropTarget {
public:
    explicit WebViewDropTarget(WebView& view)
        : m_view(&view)
    {
        ::CoCreateInstance(CLSID_DragDropHelper, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&m_helper));
    }

    void detach() { m_view = nullptr; }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** result) final
    {
        if (riid != IID_IUnknown && riid != IID_IDropTarget) {
            *result = nullptr;
            return E_NOINTERFACE;
        }
        *result = static_cast<IDropTarget*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() final { return ++m_refCount; }
    ULONG STDMETHODCALLTYPE Release() final
    {
        auto count = --m_refCount;
        if (!count)
            delete this;
        return count;
    }

    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* dataObject, DWORD keyState, POINTL pointl, DWORD* effect) final
    {
        POINT point { pointl.x, pointl.y };
        m_data = DragData::readDataObject(dataObject);
        m_hoverData = DragData::withoutContents(m_data);
        m_hasFiles = m_data.contains(DragData::fileListFormat());
        m_allowedEffect = *effect;
        if (m_view) {
            RefPtr page = m_view->page();
            page->resetCurrentDragInformation();
            auto data = dragData(m_hoverData, point, keyState);
            page->dragEntered(data);
        }
        *effect = currentEffect(*effect);
        if (m_helper && m_view)
            m_helper->DragEnter(m_view->window(), dataObject, &point, *effect);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DragOver(DWORD keyState, POINTL pointl, DWORD* effect) final
    {
        POINT point { pointl.x, pointl.y };
        m_allowedEffect = *effect;
        if (m_view) {
            auto data = dragData(m_hoverData, point, keyState);
            protect(m_view->page())->dragUpdated(data);
        }
        *effect = currentEffect(*effect);
        if (m_helper)
            m_helper->DragOver(&point, *effect);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DragLeave() final
    {
        if (m_helper)
            m_helper->DragLeave();
        exit();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Drop(IDataObject* dataObject, DWORD keyState, POINTL pointl, DWORD* effect) final
    {
        POINT point { pointl.x, pointl.y };
        m_allowedEffect = *effect;
        *effect = currentEffect(*effect);
        if (m_helper)
            m_helper->Drop(dataObject, &point, *effect);
        if (!m_view)
            return S_OK;

        if (m_hasFiles && !pageTakesDrop()) {
            auto files = m_data.take(DragData::fileListFormat());
            exit();
            openFiles(files, point);
            return S_OK;
        }

        auto data = dragData(m_data, point, keyState);
        if (m_hasFiles) {
            auto files = m_data.get(DragData::fileListFormat());
            data.setFileNames(files);
        }
        RefPtr page = m_view->page();
        page->performDragOperation(data, { }, { }, { });
        page->resetCurrentDragInformation();
        clear();
        return S_OK;
    }

private:
    bool pageTakesDrop() const
    {
        RefPtr page = m_view->page();
        return page->currentDragOperation() && page->currentDragHandlingMethod() != DragHandlingMethod::None && page->currentDragHandlingMethod() != DragHandlingMethod::PageLoad;
    }

    DWORD currentEffect(DWORD allowed) const
    {
        if (!m_view)
            return DROPEFFECT_NONE;
        // Files are never moved: the one who drags them would delete them.
        if (m_hasFiles)
            return allowed & DROPEFFECT_COPY ? DROPEFFECT_COPY : allowed & DROPEFFECT_LINK;
        RefPtr page = m_view->page();
        auto operation = page->currentDragOperation();
        if (!operation)
            return DROPEFFECT_NONE;
        auto effect = effectFromDragOperations(*operation) & allowed;
        return effect ? effect : allowed & DROPEFFECT_COPY;
    }

    DragData dragData(const DragDataMap& map, POINT point, DWORD keyState) const
    {
        OptionSet<DragApplicationFlags> flags;
        if (m_view->m_isDragSource)
            flags.add(DragApplicationFlags::IsSource);
        if (keyState & MK_CONTROL)
            flags.add(DragApplicationFlags::IsCopyKeyDown);
        auto operations = dragOperationsFromEffect(m_allowedEffect);
        // The keys choose the operation, as everywhere else. The application of the drag reads the page's choice from the effect.
        if ((keyState & MK_CONTROL) && (keyState & MK_SHIFT) && operations.contains(DragOperation::Link))
            operations = { DragOperation::Link };
        else if ((keyState & MK_CONTROL) && operations.contains(DragOperation::Copy))
            operations = { DragOperation::Copy };
        else if ((keyState & MK_SHIFT) && operations.contains(DragOperation::Move))
            operations = { DragOperation::Move, DragOperation::Generic };
        return { map, m_view->clientPointFromScreen(point), m_view->globalPointFromScreen(point), operations, flags, anyDragDestinationAction(), m_view->page()->webPageIDInMainFrameProcess() };
    }

    void exit()
    {
        if (m_view) {
            RefPtr page = m_view->page();
            POINT point { };
            ::GetCursorPos(&point);
            auto data = dragData(m_hoverData, point, 0);
            page->dragExited(data);
            page->resetCurrentDragInformation();
        }
        clear();
    }

    void clear()
    {
        m_data.clear();
        m_hoverData.clear();
        m_hasFiles = false;
    }

    // Gives the files to the window that takes dropped files, as if they were dropped on it.
    void openFiles(const Vector<String>& files, POINT point)
    {
        HWND window = m_view->window();
        while (window && !(::GetWindowLongPtr(window, GWL_EXSTYLE) & WS_EX_ACCEPTFILES))
            window = ::GetAncestor(window, GA_PARENT);
        if (!window)
            return;

        ::ScreenToClient(window, &point);
        Vector<wchar_t> names;
        for (auto& file : files) {
            names.append(file.wideCharacters().span());
            if (names.isEmpty() || names.last())
                names.append(0);
        }
        names.append(0);

        HGLOBAL global = ::GlobalAlloc(GHND, sizeof(DROPFILES) + names.sizeInBytes());
        if (!global)
            return;
        auto* dropFiles = static_cast<DROPFILES*>(::GlobalLock(global));
        dropFiles->pFiles = sizeof(DROPFILES);
        dropFiles->pt = point;
        dropFiles->fWide = TRUE;
        memcpy(dropFiles + 1, names.span().data(), names.sizeInBytes());
        ::GlobalUnlock(global);
        if (!::PostMessage(window, WM_DROPFILES, reinterpret_cast<WPARAM>(global), 0))
            ::GlobalFree(global);
    }

    ULONG m_refCount { 1 };
    WebView* m_view;
    COMPtr<IDropTargetHelper> m_helper;
    DragDataMap m_data;
    DragDataMap m_hoverData;
    DWORD m_allowedEffect { DROPEFFECT_NONE };
    bool m_hasFiles { false };
};

// The default cursors; the drag ends with the button it began with.
class WebViewDropSource final : public IDropSource {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** result) final
    {
        if (riid != IID_IUnknown && riid != IID_IDropSource) {
            *result = nullptr;
            return E_NOINTERFACE;
        }
        *result = static_cast<IDropSource*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() final { return ++m_refCount; }
    ULONG STDMETHODCALLTYPE Release() final
    {
        auto count = --m_refCount;
        if (!count)
            delete this;
        return count;
    }
    HRESULT STDMETHODCALLTYPE QueryContinueDrag(BOOL escapePressed, DWORD keyState) final
    {
        if (escapePressed || (keyState & MK_RBUTTON))
            return DRAGDROP_S_CANCEL;
        return keyState & MK_LBUTTON ? S_OK : DRAGDROP_S_DROP;
    }
    HRESULT STDMETHODCALLTYPE GiveFeedback(DWORD) final { return DRAGDROP_S_USEDEFAULTCURSORS; }

private:
    ULONG m_refCount { 1 };
};

LRESULT CALLBACK WebView::WebViewWndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    LONG_PTR longPtr = ::GetWindowLongPtr(hWnd, 0);

    if (WebView* webView = reinterpret_cast<WebView*>(longPtr))
        return webView->wndProc(hWnd, message, wParam, lParam);

    if (message == WM_CREATE) {
        LPCREATESTRUCT createStruct = reinterpret_cast<LPCREATESTRUCT>(lParam);

        // Associate the WebView with the window.
        ::SetWindowLongPtr(hWnd, 0, (LONG_PTR)createStruct->lpCreateParams);
        return 0;
    }

    return ::DefWindowProc(hWnd, message, wParam, lParam);
}

LRESULT WebView::wndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    LRESULT lResult = 0;
    bool handled = true;

    // A calendar, a color palette or a list of suggestions that is open at a field of the page.
    if (auto* openPicker = PickerWindowWin::openAt(hWnd)) {
        Ref picker = *openPicker;
        if (picker->handleHostMessage(message, wParam, lParam))
            return 0;
    }

    switch (message) {
    case WM_CLOSE:
        m_page->tryClose();
        break;
    case WM_DESTROY:
        m_isBeingDestroyed = true;
        ::RevokeDragDrop(hWnd);
        closeInternal();
        break;
    case WM_ERASEBKGND:
        lResult = 1;
        break;
    case WM_PAINT:
        lResult = onPaintEvent(hWnd, message, wParam, lParam, handled);
        break;
    case WM_PRINTCLIENT:
        lResult = onPrintClientEvent(hWnd, message, wParam, lParam, handled);
        break;
    case WM_MOUSEACTIVATE:
        setWasActivatedByMouseEvent(true);
        handled = false;
        break;
    case WM_MOUSEMOVE:
    case WM_LBUTTONDOWN:
    case WM_MBUTTONDOWN:
    case WM_RBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
    case WM_MBUTTONDBLCLK:
    case WM_RBUTTONDBLCLK:
    case WM_LBUTTONUP:
    case WM_MBUTTONUP:
    case WM_RBUTTONUP:
    case WM_MOUSELEAVE:
        lResult = onMouseEvent(hWnd, message, wParam, lParam, handled);
        break;
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL: // Lyra: horizontal wheels and touchpads scroll sideways
        lResult = onWheelEvent(hWnd, message, wParam, lParam, handled);
        break;
    case WM_HSCROLL:
        lResult = onHorizontalScroll(hWnd, message, wParam, lParam, handled);
        break;
    case WM_VSCROLL:
        lResult = onVerticalScroll(hWnd, message, wParam, lParam, handled);
        break;
    case WM_SYSKEYDOWN:
    case WM_KEYDOWN:
    case WM_SYSCHAR:
    case WM_CHAR:
    case WM_SYSKEYUP:
    case WM_KEYUP:
        lResult = onKeyEvent(hWnd, message, wParam, lParam, handled);
        break;
    case WM_SIZE:
        lResult = onSizeEvent(hWnd, message, wParam, lParam, handled);
        break;
    case WM_WINDOWPOSCHANGED:
        lResult = onWindowPositionChangedEvent(hWnd, message, wParam, lParam, handled);
        break;
    case WM_SETFOCUS:
        lResult = onSetFocusEvent(hWnd, message, wParam, lParam, handled);
        break;
    case WM_KILLFOCUS:
        lResult = onKillFocusEvent(hWnd, message, wParam, lParam, handled);
        break;
    case WM_TIMER:
        lResult = onTimerEvent(hWnd, message, wParam, lParam, handled);
        break;
    case WM_SHOWWINDOW:
        lResult = onShowWindowEvent(hWnd, message, wParam, lParam, handled);
        break;
    case WM_SETCURSOR:
        lResult = onSetCursor(hWnd, message, wParam, lParam, handled);
        break;
    case WM_MENUCOMMAND:
        lResult = onMenuCommand(hWnd, message, wParam, lParam, handled);
        break;
    case performDragMessage:
        performDrag();
        break;
    case WM_INPUT:
        lResult = onRawInput(hWnd, message, wParam, lParam, handled);
        break;
    case WM_IME_SETCONTEXT:
        // The page draws the composition itself; the candidate window stays the input method's.
        return ::DefWindowProc(hWnd, message, wParam, lParam & ~static_cast<LPARAM>(ISC_SHOWUICOMPOSITIONWINDOW));
    case WM_IME_STARTCOMPOSITION:
        m_isComposing = true;
        updateInputMethod();
        break;
    case WM_IME_COMPOSITION:
        onInputMethodComposition(lParam);
        break;
    case WM_IME_ENDCOMPOSITION:
        m_isComposing = false;
        if (std::exchange(m_pageHasComposition, false))
            m_page->setComposition(emptyString(), { }, 0, 0);
        updateInputMethod();
        break;
    case WM_IME_REQUEST:
        lResult = onInputMethodRequest(wParam, lParam, handled);
        break;
    case WM_COMMAND:
        SendMessage(GetParent(hWnd), message, wParam, lParam);
        break;
    default:
        handled = false;
        break;
    }

    if (!handled)
        lResult = ::DefWindowProc(hWnd, message, wParam, lParam);

    return lResult;
}

bool WebView::registerWebViewWindowClass()
{
    static bool haveRegisteredWindowClass = false;
    if (haveRegisteredWindowClass)
        return true;
    haveRegisteredWindowClass = true;

    WNDCLASSEX wcex;

    wcex.cbSize = sizeof(WNDCLASSEX);
    wcex.style = CS_DBLCLKS;
    wcex.lpfnWndProc = WebView::WebViewWndProc;
    wcex.cbClsExtra = 0;
    wcex.cbWndExtra = sizeof(WebView*);
    wcex.hInstance = instanceHandle();
    wcex.hIcon = 0;
    wcex.hCursor = ::LoadCursor(0, IDC_ARROW);
    wcex.hbrBackground = 0;
    wcex.lpszMenuName = 0;
    wcex.lpszClassName = kWebKit2WebViewWindowClassName;
    wcex.hIconSm = 0;

    return !!::RegisterClassEx(&wcex);
}

WebView::WebView(RECT rect, const API::PageConfiguration& configuration, HWND parentWindow)
    : m_pageClient(makeUniqueWithoutRefCountedCheck<PageClientImpl>(*this))
{
    registerWebViewWindowClass();

    m_window = ::CreateWindowExW(0, kWebKit2WebViewWindowClassName, 0, WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN | WS_VISIBLE,
        rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top, parentWindow ? parentWindow : HWND_MESSAGE, 0, instanceHandle(), this);
    ASSERT(::IsWindow(m_window));
    // We only check our window style, and not ::IsWindowVisible, because m_isVisible only tracks
    // this window's visibility status, while ::IsWindowVisible takes our ancestors' visibility
    // status into account. <http://webkit.org/b/54104>
    ASSERT(m_isVisible == static_cast<bool>(::GetWindowLong(m_window, GWL_STYLE) & WS_VISIBLE));

    Ref pageConfiguration = configuration.copy();
    pageConfiguration->preferences().setAllowTestOnlyIPC(pageConfiguration->allowTestOnlyIPC());
    WebProcessPool& processPool = pageConfiguration->processPool();
    lazyInitialize(m_page, processPool.createWebPage(*m_pageClient, WTF::move(pageConfiguration)));

    auto& configurationFromPage = m_page->configuration();
    // Custom schemes of the configuration (WKPageConfigurationSetURLSchemeHandler), as WKWebView does;
    // before initializeWebPage, so the web page is created knowing them.
    Vector<std::pair<String, Ref<WebURLSchemeHandler>>> schemeHandlers;
    for (auto& pair : const_cast<API::PageConfiguration&>(configurationFromPage).urlSchemeHandlers())   // (the getter is not const; it only reads)
        schemeHandlers.append({ pair.key, pair.value.copyRef() });
    for (auto& [scheme, handler] : schemeHandlers)
        m_page->setURLSchemeHandlerForScheme(WTF::move(handler), scheme);
    m_page->initializeWebPage(configurationFromPage.openedSite(), configurationFromPage.initialSandboxFlags(), configurationFromPage.initialReferrerPolicy());

    m_page->setIntrinsicDeviceScaleFactor(deviceScaleFactorForWindow(m_window));

#if ENABLE(REMOTE_INSPECTOR)
    m_page->setURLSchemeHandlerForScheme(RemoteInspectorProtocolHandler::create(*m_page), "inspector"_s);
#endif

    // FIXME: Initializing the tooltip window here matches WebKit win, but seems like something
    // we could do on demand to save resources.
    initializeToolTipWindow();

    // Initialize the top level parent window and register it with the WindowMessageBroadcaster.
    windowAncestryDidChange();

    allWebViews().append(this);

    m_dropTarget = adoptCOM(new WebViewDropTarget(*this));
    ::RegisterDragDrop(m_window, m_dropTarget.get());
}

WebView::~WebView()
{
    allWebViews().removeFirst(this);
    m_dropTarget->detach();

    // Tooltip window needs to be explicitly destroyed since it isn't a WS_CHILD.
    if (::IsWindow(m_toolTipWindow))
        ::DestroyWindow(m_toolTipWindow);
}

void WebView::initialize()
{
    if (shouldInitializeTrackPointHack()) {
        // If we detected a registry key belonging to a TrackPoint driver, then create fake
        // scrollbars, so the WebView will receive WM_VSCROLL and WM_HSCROLL messages.
        // We create an invisible vertical scrollbar and an invisible horizontal scrollbar to allow
        // for receiving both types of messages.
        ::CreateWindow(TEXT("SCROLLBAR"), TEXT("FAKETRACKPOINTHSCROLLBAR"), WS_CHILD | WS_VISIBLE | SBS_HORZ, 0, 0, 0, 0, m_window, 0, instanceHandle(), 0);
        ::CreateWindow(TEXT("SCROLLBAR"), TEXT("FAKETRACKPOINTVSCROLLBAR"), WS_CHILD | WS_VISIBLE | SBS_VERT, 0, 0, 0, 0, m_window, 0, instanceHandle(), 0);
    }
}

void WebView::setParentWindow(HWND parentWindow)
{
    if (m_window) {
        // If the host window hasn't changed, bail.
        if (::GetParent(m_window) == parentWindow)
            return;
        if (parentWindow)
            ::SetParent(m_window, parentWindow);
        else if (!m_isBeingDestroyed) {
            // Turn the WebView into a message-only window so it will no longer be a child of the
            // old parent window and will be hidden from screen. We only do this when
            // isBeingDestroyed() is false because doing this while handling WM_DESTROY can leave
            // m_window in a weird state (see <http://webkit.org/b/29337>).
            ::SetParent(m_window, HWND_MESSAGE);
        }
    }

    windowAncestryDidChange();
}

static HWND findTopLevelParentWindow(HWND window)
{
    if (!window)
        return 0;

    HWND current = window;
    for (HWND parent = GetParent(current); current; current = parent, parent = GetParent(parent)) {
        if (!parent || !(GetWindowLongPtr(current, GWL_STYLE) & (WS_POPUP | WS_CHILD)))
            return current;
    }
    ASSERT_NOT_REACHED();
    return 0;
}

void WebView::windowAncestryDidChange()
{
    HWND newTopLevelParentWindow;
    if (m_window)
        newTopLevelParentWindow = findTopLevelParentWindow(m_window);
    else {
        // There's no point in tracking active state changes of our parent window if we don't have
        // a window ourselves.
        newTopLevelParentWindow = 0;
    }

    if (newTopLevelParentWindow == m_topLevelParentWindow)
        return;

    if (m_topLevelParentWindow)
        WindowMessageBroadcaster::removeListener(m_topLevelParentWindow, this);

    m_topLevelParentWindow = newTopLevelParentWindow;

    if (m_topLevelParentWindow)
        WindowMessageBroadcaster::addListener(m_topLevelParentWindow, this);

    updateActiveState();
}

LRESULT WebView::onMouseEvent(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam, bool& handled)
{
    float movementX = 0;
    float movementY = 0;
    if (m_isPointerLocked) {
        // Motion arrives as WM_INPUT while locked. The cursor stays put, so button events are
        // reported where the lock began.
        if (message == WM_MOUSEMOVE || message == WM_MOUSELEAVE) {
            handled = true;
            return 0;
        }
        lParam = MAKELPARAM(m_pointerLockPoint.x, m_pointerLockPoint.y);
    } else if (message == WM_MOUSEMOVE) {
        POINT screenPoint = { static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)) };
        ::ClientToScreen(hWnd, &screenPoint);
        if (m_lastMouseScreenPoint) {
            float scale = m_page->intrinsicDeviceScaleFactor();
            movementX = (screenPoint.x - m_lastMouseScreenPoint->x) / scale;
            movementY = (screenPoint.y - m_lastMouseScreenPoint->y) / scale;
        }
        // The cursor hidden over a still fullscreen video comes back once the mouse really moves
        // (Windows also sends WM_MOUSEMOVE without a move, when the window under it changes).
        if (m_cursorHiddenUntilMouseMoves && (!m_lastMouseScreenPoint || movementX || movementY))
            setCursorHiddenUntilMouseMoves(false);
        m_lastMouseScreenPoint = screenPoint;
    } else if (message == WM_MOUSELEAVE)
        m_lastMouseScreenPoint = std::nullopt;

    Ref mouseEvent = NativeWebMouseEvent::create(hWnd, message, wParam, lParam, m_wasActivatedByMouseEvent, m_page->intrinsicDeviceScaleFactor(), movementX, movementY);
    setWasActivatedByMouseEvent(false);

    switch (message) {
    case WM_LBUTTONDOWN:
    case WM_MBUTTONDOWN:
    case WM_RBUTTONDOWN:
        finishInputMethodComposition();
        ::SetFocus(m_window);
        ::SetCapture(m_window);
        break;
    case WM_LBUTTONUP:
    case WM_MBUTTONUP:
    case WM_RBUTTONUP:
        ::ReleaseCapture();
        break;
    case WM_MOUSEMOVE:
        startTrackingMouseLeave();
        break;
    case WM_MOUSELEAVE:
        stopTrackingMouseLeave();
        break;
    case WM_LBUTTONDBLCLK:
    case WM_MBUTTONDBLCLK:
    case WM_RBUTTONDBLCLK:
        break;
    default:
        ASSERT_NOT_REACHED();
    }

    m_page->handleMouseEvent(WTF::move(mouseEvent));

    handled = true;
    return 0;
}

void WebView::sendPreciseWheelEvent(POINT clientPoint, float deltaX, float deltaY, unsigned modifiers)
{
    if (!m_page || !m_window)
        return;
    const float scale = m_page->intrinsicDeviceScaleFactor();
    POINT screenPoint = clientPoint;
    ::ClientToScreen(m_window, &screenPoint);
    OptionSet<WebEventModifier> eventModifiers;
    if (modifiers & 1)
        eventModifiers.add(WebEventModifier::ShiftKey);
    if (modifiers & 2)
        eventModifiers.add(WebEventModifier::ControlKey);
    if (modifiers & 4)
        eventModifiers.add(WebEventModifier::AltKey);
    // One wheel notch scrolls 150 px (3 lines of 40 px, x1.25: WebEventFactory).
    constexpr float pixelsPerNotch = 150;
    WebWheelEventInit init {
        { WebEventType::Wheel, eventModifiers, MonotonicTime::now() },
        {
            .position = flooredIntPoint(WebCore::FloatPoint(clientPoint.x / scale, clientPoint.y / scale)),
            .globalPosition = flooredIntPoint(WebCore::FloatPoint(screenPoint.x / scale, screenPoint.y / scale)),
            .delta = WebCore::FloatSize(deltaX / scale, deltaY / scale),
            .wheelTicks = WebCore::FloatSize(deltaX / scale / pixelsPerNotch, deltaY / scale / pixelsPerNotch),
            .granularity = WebWheelEvent::Granularity::ScrollByPixelWheelEvent,
            .hasPreciseScrollingDeltas = true,
        }
    };
    MSG nativeEvent = { };
    nativeEvent.hwnd = m_window;
    nativeEvent.message = WM_MOUSEWHEEL;
    nativeEvent.lParam = MAKELPARAM(screenPoint.x, screenPoint.y);
    nativeEvent.time = ::GetMessageTime();
    nativeEvent.pt = screenPoint;
    m_page->handleNativeWheelEvent(NativeWebWheelEvent::create(WTF::move(init), nativeEvent));
}

void WebView::scalePageAroundPoint(double scale, POINT clientPoint)
{
    if (!m_page)
        return;
    const float deviceScale = m_page->intrinsicDeviceScaleFactor();
    const double current = m_page->pageScaleFactor();
    if (current <= 0 || scale <= 0)
        return;
    // WebPage::didScalePageInViewCoordinates puts the new scroll position at
    // (scroll - origin) * ratio. Keeping the point c (view coordinates) still needs
    // (scroll + c) * ratio - c, which is that with origin = c * (1 / ratio - 1).
    const double ratio = scale / current;
    const double cx = clientPoint.x / deviceScale, cy = clientPoint.y / deviceScale;
    const WebCore::IntPoint origin(static_cast<int>(std::lround(cx * (1 / ratio - 1))), static_cast<int>(std::lround(cy * (1 / ratio - 1))));
    protect(m_page)->scalePageInViewCoordinates(scale, origin);
}

LRESULT WebView::onWheelEvent(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam, bool& handled)
{
    Ref wheelEvent = NativeWebWheelEvent::create(hWnd, message, wParam, lParam, m_page->intrinsicDeviceScaleFactor());
    if (wheelEvent->controlKey()) {
        // We do not want WebKit to handle Control + Wheel, this should be handled by the client application
        // to zoom the page.
        handled = false;
        return 0;
    }

    m_page->handleNativeWheelEvent(WTF::move(wheelEvent));

    handled = true;
    return 0;
}

LRESULT WebView::onHorizontalScroll(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam, bool& handled)
{
    ScrollDirection direction;
    ScrollGranularity granularity;
    switch (LOWORD(wParam)) {
    case SB_LINELEFT:
        granularity = ScrollGranularity::Line;
        direction = ScrollDirection::ScrollLeft;
        break;
    case SB_LINERIGHT:
        granularity = ScrollGranularity::Line;
        direction = ScrollDirection::ScrollRight;
        break;
    case SB_PAGELEFT:
        granularity = ScrollGranularity::Document;
        direction = ScrollDirection::ScrollLeft;
        break;
    case SB_PAGERIGHT:
        granularity = ScrollGranularity::Document;
        direction = ScrollDirection::ScrollRight;
        break;
    default:
        handled = false;
        return 0;
    }

    m_page->scrollBy(direction, granularity);

    handled = true;
    return 0;
}

LRESULT WebView::onVerticalScroll(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam, bool& handled)
{
    ScrollDirection direction;
    ScrollGranularity granularity;
    switch (LOWORD(wParam)) {
    case SB_LINEDOWN:
        granularity = ScrollGranularity::Line;
        direction = ScrollDirection::ScrollDown;
        break;
    case SB_LINEUP:
        granularity = ScrollGranularity::Line;
        direction = ScrollDirection::ScrollUp;
        break;
    case SB_PAGEDOWN:
        granularity = ScrollGranularity::Document;
        direction = ScrollDirection::ScrollDown;
        break;
    case SB_PAGEUP:
        granularity = ScrollGranularity::Document;
        direction = ScrollDirection::ScrollUp;
        break;
    default:
        handled = false;
        return 0;
    }

    m_page->scrollBy(direction, granularity);

    handled = true;
    return 0;
}

LRESULT WebView::onKeyEvent(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam, bool& handled)
{
#if ENABLE(POINTER_LOCK)
    if (m_isPointerLocked && message == WM_KEYDOWN && wParam == VK_ESCAPE) {
        m_page->resetPointerLockState();
        handled = true;
        return 0;
    }
#endif
    Vector<MSG> pendingCharEvents;
    if (message == WM_KEYDOWN) {
        MSG msg;
        // WM_SYSCHAR events should not be removed, because WebKit is using WM_SYSCHAR for access keys and they can't be canceled.
        while (PeekMessage(&msg, hWnd, WM_CHAR, WM_DEADCHAR, PM_REMOVE)) {
            if (msg.message == WM_CHAR)
                pendingCharEvents.append(msg);
        }
    }
    m_page->handleKeyboardEvent(NativeWebKeyboardEvent::create(hWnd, message, wParam, lParam, WTF::move(pendingCharEvents)));

    // We claim here to always have handled the event. If the event is not in fact handled, we will
    // find out later in didNotHandleKeyEvent.
    handled = true;
    return 0;
}

static Vector<BYTE> inputMethodData(HIMC context, DWORD which)
{
    LONG size = ::ImmGetCompositionStringW(context, which, nullptr, 0);
    Vector<BYTE> data(std::max<LONG>(size, 0));
    if (size > 0)
        ::ImmGetCompositionStringW(context, which, data.mutableSpan().data(), size);
    return data;
}

static String inputMethodString(HIMC context, DWORD which)
{
    auto data = inputMethodData(context, which);
    return String(std::span { reinterpret_cast<const char16_t*>(data.span().data()), data.size() / sizeof(char16_t) });
}

void WebView::onInputMethodComposition(LPARAM changes)
{
    HIMC context = ::ImmGetContext(m_window);
    if (!context)
        return;

    // Both may come in one message: a finished piece, and the next composition after it.
    if (changes & GCS_RESULTSTR) {
        m_pageHasComposition = false;
        m_page->confirmComposition(inputMethodString(context, GCS_RESULTSTR));
    }

    if (changes & GCS_COMPSTR) {
        String text = inputMethodString(context, GCS_COMPSTR);
        const unsigned length = text.length();
        unsigned cursor = length;
        if (LONG position = ::ImmGetCompositionStringW(context, GCS_CURSORPOS, nullptr, 0); position >= 0)
            cursor = std::min<unsigned>(LOWORD(position), length);

        // Each clause has a line under it, the one being converted a thick line.
        auto attributes = inputMethodData(context, GCS_COMPATTR);
        auto clauseData = inputMethodData(context, GCS_COMPCLAUSE);
        std::span clauses { reinterpret_cast<const DWORD*>(clauseData.span().data()), clauseData.size() / sizeof(DWORD) };
        Vector<CompositionUnderline> underlines;
        unsigned anchor = 0;
        bool hasTarget = false;
        for (size_t i = 0; i + 1 < clauses.size(); ++i) {
            unsigned start = clauses[i], end = std::min<unsigned>(clauses[i + 1], length);
            if (start >= end)
                continue;
            bool isTarget = start < attributes.size() && (attributes[start] == ATTR_TARGET_CONVERTED || attributes[start] == ATTR_TARGET_NOTCONVERTED);
            if (isTarget && !std::exchange(hasTarget, true))
                anchor = start;
            underlines.append({ start, end, CompositionUnderlineColor::TextColor, Color::black, isTarget });
        }
        if (underlines.isEmpty() && length)
            underlines.append({ 0, length, CompositionUnderlineColor::TextColor, Color::black, false });

        if (length || m_pageHasComposition)
            m_page->setComposition(text, WTF::move(underlines), cursor, anchor);
        m_pageHasComposition = length;
    } else if (!changes && std::exchange(m_pageHasComposition, false))
        m_page->setComposition(emptyString(), { }, 0, 0);

    ::ImmReleaseContext(m_window, context);
}

// The caret (or the clause being converted) in pixels of this window.
std::optional<RECT> WebView::inputMethodCaretRect() const
{
    auto& state = m_page->editorState();
    if (!state.hasVisualData())
        return std::nullopt;
    FloatRect caret = state.visualData->caretRectAtStart;
    if (caret.height() <= 0)
        return std::nullopt;
    caret.scale(m_page->deviceScaleFactor());
    IntRect rect = enclosingIntRect(caret);
    return RECT { rect.x(), rect.y(), rect.x() + std::max(1, rect.width()), rect.maxY() };
}

LRESULT WebView::onInputMethodRequest(WPARAM request, LPARAM lParam, bool& handled)
{
    auto caret = inputMethodCaretRect();
    if (request != IMR_QUERYCHARPOSITION || !lParam || !caret) {
        handled = false;
        return 0;
    }

    auto& position = *reinterpret_cast<IMECHARPOSITION*>(lParam);
    position.pt = { caret->left, caret->top };
    ::ClientToScreen(m_window, &position.pt);
    position.cLineHeight = caret->bottom - caret->top;
    ::GetClientRect(m_window, &position.rcDocument);
    ::MapWindowPoints(m_window, nullptr, reinterpret_cast<POINT*>(&position.rcDocument), 2);
    return TRUE;
}

// Called when the caret, the focused field or the focus of this window changes.
void WebView::updateInputMethod()
{
    if (m_isBeingDestroyed || !m_window || !m_page || ::GetFocus() != m_window)
        return;

    // Only text fields take an input method: elsewhere keys are the page's shortcuts, and a password
    // must not be shown in a candidate window. Not in the middle of a composition: a page that
    // rebuilds its field has nothing editable for a moment.
    auto& state = m_page->editorState();
    bool enable = state.isContentEditable && !state.isInPasswordField;
    if (enable != m_inputMethodEnabled && !m_isComposing) {
        m_inputMethodEnabled = enable;
        ::ImmAssociateContextEx(m_window, nullptr, enable ? IACE_DEFAULT : 0);
    }

    auto caret = m_inputMethodEnabled ? inputMethodCaretRect() : std::nullopt;
    if (!caret) {
        if (std::exchange(m_systemCaretHeight, 0))
            ::DestroyCaret();
        return;
    }

    // Some input methods look for the system caret. It is never shown: the page draws its own.
    int height = caret->bottom - caret->top;
    if (height != m_systemCaretHeight && ::CreateCaret(m_window, nullptr, 1, height))
        m_systemCaretHeight = height;
    ::SetCaretPos(caret->left, caret->top);

    if (HIMC context = ::ImmGetContext(m_window)) {
        COMPOSITIONFORM composition { CFS_POINT, { caret->left, caret->top }, { } };
        ::ImmSetCompositionWindow(context, &composition);
        CANDIDATEFORM candidate { 0, CFS_EXCLUDE, { caret->left, caret->bottom }, *caret };
        ::ImmSetCandidateWindow(context, &candidate);
        ::ImmReleaseContext(m_window, context);
    }
}

// The text typed so far stays in the page.
void WebView::finishInputMethodComposition()
{
    if (!m_isComposing)
        return;
    if (HIMC context = ::ImmGetContext(m_window)) {
        ::ImmNotifyIME(context, NI_COMPOSITIONSTR, CPS_COMPLETE, 0);
        ::ImmReleaseContext(m_window, context);
    }
}

// The page itself ended the composition.
void WebView::discardInputMethodComposition()
{
    m_pageHasComposition = false;
    if (!m_isComposing || !m_window)
        return;
    if (HIMC context = ::ImmGetContext(m_window)) {
        ::ImmNotifyIME(context, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
        ::ImmReleaseContext(m_window, context);
    }
}

static void drawPageBackground(HDC dc, const WebPageProxy* page, const IntRect& rect)
{
    auto& backgroundColor = page->backgroundColor();
    if (!backgroundColor || backgroundColor.value().isVisible())
        return;

    auto scaledRect = rect;
    scaledRect.scale(page->intrinsicDeviceScaleFactor());
    RECT viewRect = scaledRect;
    ::FillRect(dc, &viewRect, reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1));
}

void WebView::paint(HDC hdc, const IntRect& dirtyRect)
{
    if (dirtyRect.isEmpty())
        return;
    m_page->endPrinting();
    if (m_page->drawingArea()) {
        auto painter = [&](auto drawingArea) {
            // FIXME: We should port WebKit1's rect coalescing logic here.
            Region unpaintedRegion;
            auto intrinsicDeviceScaleFactor = m_page->intrinsicDeviceScaleFactor();
#if USE(CAIRO)
            cairo_surface_t* surface = cairo_win32_surface_create(hdc);
            cairo_surface_set_device_scale(surface, intrinsicDeviceScaleFactor, intrinsicDeviceScaleFactor);
            cairo_t* context = cairo_create(surface);

            drawingArea->paint(context, dirtyRect, unpaintedRegion);
    
            cairo_destroy(context);
            cairo_surface_destroy(surface);
#elif USE(SKIA)
            WebCore::IntRect scaledRect = dirtyRect;
            scaledRect.scale(intrinsicDeviceScaleFactor);
            auto info = SkImageInfo::MakeN32Premul(scaledRect.width(), scaledRect.height(), SkColorSpace::MakeSRGB());
            auto surface = SkSurfaces::Raster(info);
            auto canvas = surface->getCanvas();
            // Before the first page has drawn anything: the color of an empty page. (It was black.)
            auto color = pageBackgroundColor();
            if (!color.isValid())
                color = m_useDarkAppearance ? WebCore::Color { WebCore::SRGBA<uint8_t> { 30, 30, 30 } } : WebCore::Color { WebCore::Color::white };
            canvas->clear(SkColor4f(color));
            canvas->scale(intrinsicDeviceScaleFactor, intrinsicDeviceScaleFactor);
            canvas->translate(-dirtyRect.x(), -dirtyRect.y());

            drawingArea->paint(canvas, dirtyRect, unpaintedRegion);

            SkPixmap pixmap;
            if (surface->peekPixels(&pixmap)) {
                auto bitmapInfo = WebCore::BitmapInfo::createBottomUp({ pixmap.width(), pixmap.height() });
                SetDIBitsToDevice(hdc, scaledRect.x(), scaledRect.y(), pixmap.width(), pixmap.height(), 0, 0, 0, pixmap.height(), pixmap.addr(), &bitmapInfo, DIB_RGB_COLORS);
            }
#endif
    
            auto unpaintedRects = unpaintedRegion.rects();
            for (auto& rect : unpaintedRects)
                drawPageBackground(hdc, m_page.get(), rect);
        };
#if USE(GRAPHICS_LAYER_WC)
        painter(static_cast<DrawingAreaProxyWC*>(m_page->drawingArea()));
#else
        painter(static_cast<DrawingAreaProxyCoordinatedGraphics*>(m_page->drawingArea()));
#endif
    } else
        drawPageBackground(hdc, m_page.get(), dirtyRect);
}

LRESULT WebView::onPaintEvent(HWND hWnd, UINT message, WPARAM, LPARAM, bool& handled)
{
    // Update child windows now so that any areas of our window they reveal will be included in the
    // invalid region that ::BeginPaint sees.

    PAINTSTRUCT paintStruct;
    HDC hdc = ::BeginPaint(m_window, &paintStruct);
    FloatRect dirtyRect(paintStruct.rcPaint);
    dirtyRect.scale(1 / m_page->intrinsicDeviceScaleFactor());
    paint(hdc, enclosingIntRect(dirtyRect));

    ::EndPaint(m_window, &paintStruct);

    handled = true;
    return 0;
}

LRESULT WebView::onPrintClientEvent(HWND hWnd, UINT, WPARAM wParam, LPARAM, bool& handled)
{
    HDC hdc = reinterpret_cast<HDC>(wParam);
    RECT winRect;
    ::GetClientRect(hWnd, &winRect);

    paint(hdc, winRect);

    handled = true;
    return 0;
}

WebCore::Color WebView::pageBackgroundColor()
{
#if USE(GRAPHICS_LAYER_WC)
    if (RefPtr drawingArea = m_page ? dynamicDowncast<DrawingAreaProxyWC>(m_page->drawingArea()) : nullptr; drawingArea && drawingArea->pageBackgroundColor().isValid())
        m_lastPageBackgroundColor = drawingArea->pageBackgroundColor();
#endif
    return m_lastPageBackgroundColor;
}

// Until the first frame of the new size comes, the place the window has grown by shows what is painted here.
// The frames of a low integrity process get copied into the window: DXGI gives it no swap chain that could
// bring a background color. The place needs no painting after that, which could go over the new frame.
void WebView::fillRevealedArea(const RECT& oldRect, const RECT& newRect)
{
    auto color = pageBackgroundColor();
    if (!color.isValid() || (newRect.right <= oldRect.right && newRect.bottom <= oldRect.bottom))
        return;
    HDC hdc = ::GetDC(m_compositingWindow);
    if (!hdc)
        return;
    auto [red, green, blue, alpha] = color.toColorTypeLossy<WebCore::SRGBA<uint8_t>>().resolved();
    ::SetDCBrushColor(hdc, RGB(red, green, blue));
    const RECT areas[] = {
        { oldRect.right, 0, newRect.right, newRect.bottom },
        { 0, oldRect.bottom, std::min(oldRect.right, newRect.right), newRect.bottom },
    };
    for (auto& area : areas) {
        if (area.left >= area.right || area.top >= area.bottom)
            continue;
        ::FillRect(hdc, &area, static_cast<HBRUSH>(::GetStockObject(DC_BRUSH)));
        ::ValidateRect(m_compositingWindow, &area);
    }
    ::ReleaseDC(m_compositingWindow, hdc);
}

LRESULT WebView::onSizeEvent(HWND hwnd, UINT, WPARAM, LPARAM lParam, bool& handled)
{
    if (m_isPointerLocked)
        clipCursorToView();
    // (Before the drawing area learns the size: the GPU process sizes its frames by this window.)
    if (m_compositingWindow) {
        RECT oldRect { };
        ::GetClientRect(m_compositingWindow, &oldRect);
        ::SetWindowPos(m_compositingWindow, nullptr, 0, 0, LOWORD(lParam), HIWORD(lParam), SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOMOVE);
        fillRevealedArea(oldRect, { 0, 0, LOWORD(lParam), HIWORD(lParam) });
    }
    float intrinsicDeviceScaleFactor = deviceScaleFactorForWindow(hwnd);
    if (m_page)
        m_page->setIntrinsicDeviceScaleFactor(intrinsicDeviceScaleFactor);
    m_viewSize = expandedIntSize(FloatSize(LOWORD(lParam), HIWORD(lParam)) / intrinsicDeviceScaleFactor);

    if (m_page && m_page->drawingArea()) {
        // FIXME specify correctly layerPosition.
        m_page->drawingArea()->setSize(m_viewSize, m_nextResizeScrollOffset);
        m_nextResizeScrollOffset = IntSize();
    }

    handled = true;
    return 0;
}

LRESULT WebView::onWindowPositionChangedEvent(HWND hWnd, UINT, WPARAM, LPARAM lParam, bool& handled)
{
    if (m_isPointerLocked)
        clipCursorToView();
    const UINT flags = reinterpret_cast<WINDOWPOS*>(lParam)->flags;
    if (flags & SWP_SHOWWINDOW)
        updateActiveStateSoon(hWnd);
    // Lyra: SetWindowPos with SWP_SHOWWINDOW / SWP_HIDEWINDOW shows or hides the view without a
    // WM_SHOWWINDOW, so m_isVisible kept the old state: a view hidden with ShowWindow and shown again
    // by SetWindowPos stayed "hidden" for the page (no rendering updates, requestAnimationFrame
    // stopped, CSS animations suspended) although it was on screen.
    if ((flags & SWP_SHOWWINDOW) && !m_isVisible)
        setIsVisible(true);
    else if ((flags & SWP_HIDEWINDOW) && m_isVisible)
        setIsVisible(false);

    handled = false;
    return 0;
}

LRESULT WebView::onSetFocusEvent(HWND, UINT, WPARAM, LPARAM lParam, bool& handled)
{
    m_page->activityStateDidChange(ActivityState::IsFocused);
#if ENABLE(GAMEPAD)
    UIGamepadProvider::singleton().viewBecameActive(*m_page);
#endif
    updateInputMethod();
    handled = true;
    return 0;
}

LRESULT WebView::onKillFocusEvent(HWND, UINT, WPARAM, LPARAM lParam, bool& handled)
{
    finishInputMethodComposition();
    if (std::exchange(m_systemCaretHeight, 0))
        ::DestroyCaret();
    m_page->activityStateDidChange(ActivityState::IsFocused);
    handled = true;
    return 0;
}

LRESULT WebView::onTimerEvent(HWND hWnd, UINT, WPARAM wParam, LPARAM, bool& handled)
{
    switch (wParam) {
    case UpdateActiveStateTimer:
        ::KillTimer(hWnd, UpdateActiveStateTimer);
        updateActiveState();
        break;
    }

    handled = true;
    return 0;
}

LRESULT WebView::onShowWindowEvent(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam, bool& handled)
{
    // lParam is 0 when the message is sent because of a ShowWindow call.
    // FIXME: Since we don't get notified when an ancestor window is hidden or shown, we will keep
    // painting even when we have a hidden ancestor. <http://webkit.org/b/54104>
    if (!lParam)
        setIsVisible(wParam);

    handled = false;
    return 0;
}

LRESULT WebView::onSetCursor(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam, bool& handled)
{
    if ((m_isPointerLocked || m_cursorHiddenUntilMouseMoves) && LOWORD(lParam) == HTCLIENT) {
        ::SetCursor(nullptr);
        return 0;
    }
    if (!m_lastCursorSet) {
        handled = false;
        return 0;
    }

    ::SetCursor(m_lastCursorSet);
    return 0;
}

LRESULT WebView::onMenuCommand(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam, bool& handled)
{
#if ENABLE(CONTEXT_MENUS)
    auto hMenu = reinterpret_cast<HMENU>(lParam);
    auto index = static_cast<unsigned>(wParam);

    MENUITEMINFO menuItemInfo;
    menuItemInfo.cbSize = sizeof(menuItemInfo);
    menuItemInfo.cch = 0;
    menuItemInfo.fMask = MIIM_STRING;
    ::GetMenuItemInfo(hMenu, index, TRUE, &menuItemInfo);

    menuItemInfo.cch++;
    Vector<WCHAR> buffer(menuItemInfo.cch);
    menuItemInfo.dwTypeData = buffer.mutableSpan().data();
    menuItemInfo.fMask |= MIIM_ID;

    ::GetMenuItemInfo(hMenu, index, TRUE, &menuItemInfo);

    String title(buffer.span().data(), menuItemInfo.cch);
    // The menu holds the public tags, so that a menu built by the embedder works here too.
    ContextMenuAction action = toImpl(static_cast<WKContextMenuItemTag>(menuItemInfo.wID));
    bool enabled = !(menuItemInfo.fState & MFS_DISABLED);
    bool checked = menuItemInfo.fState & MFS_CHECKED;
    WebContextMenuItemData item(ContextMenuItemType::Action, action, WTF::move(title), enabled, checked);
    RefPtr contextMenu = static_cast<WebContextMenuProxyWin*>(m_page->activeContextMenu());
    m_page->contextMenuItemSelected(item, contextMenu->frameInfo());

    handled = true;
#else
    UNUSED_PARAM(hWnd);
    UNUSED_PARAM(message);
    UNUSED_PARAM(wParam);
    UNUSED_PARAM(lParam);
    handled = false;
#endif

    return 0;
}

void WebView::updateActiveState()
{
    m_page->activityStateDidChange(ActivityState::WindowIsActive);
#if ENABLE(GAMEPAD)
    if (isWindowActive())
        UIGamepadProvider::singleton().viewBecameActive(*m_page);
    else
        UIGamepadProvider::singleton().viewBecameInactive(*m_page);
#endif
}

Vector<WebView*>& WebView::allWebViews()
{
    static NeverDestroyed<Vector<WebView*>> views;
    return views;
}

WebPageProxy* WebView::pageForGamepadInput()
{
    WebView* candidate = nullptr;
    for (auto* view : allWebViews()) {
        if (!view->m_window || !view->m_page || !::IsWindowVisible(view->m_window) || !view->isWindowActive())
            continue;
        if (view->isFocused())
            return view->m_page.get();
        if (!candidate)
            candidate = view;
    }
    return candidate ? candidate->m_page.get() : nullptr;
}

void WebView::updateActiveStateSoon(HWND window)
{
    // Lyra: a view created with WS_VISIBLE gets WM_WINDOWPOSCHANGED (SWP_SHOWWINDOW) inside
    // CreateWindowEx, before m_window is set. SetTimer(nullptr, id, ...) then made a thread timer
    // with a new id that nobody killed: one USER object leaked per tab, and the UI thread kept
    // getting WM_TIMER for it. The timer goes on the window the message came for instead.
    if (!window)
        window = m_window;
    if (!window)
        return;

    // This function is called while processing the WM_NCACTIVATE message.
    // While processing WM_NCACTIVATE when we are being deactivated, GetActiveWindow() will
    // still return our window. If we were to call updateActiveState() in that case, we would
    // wrongly think that we are still the active window. To work around this, we update our
    // active state after a 0-delay timer fires, at which point GetActiveWindow() will return
    // the newly-activated window.

    ::SetTimer(window, UpdateActiveStateTimer, 0, 0);
}

static bool initCommonControls()
{
    static bool haveInitialized = false;
    if (haveInitialized)
        return true;

    INITCOMMONCONTROLSEX init;
    init.dwSize = sizeof(init);
    init.dwICC = ICC_TREEVIEW_CLASSES;
    haveInitialized = !!::InitCommonControlsEx(&init);
    return haveInitialized;
}

void WebView::initializeToolTipWindow()
{
    if (!initCommonControls())
        return;

    m_toolTipWindow = ::CreateWindowEx(WS_EX_TRANSPARENT, TOOLTIPS_CLASS, 0, WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP,
        CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
        m_window, 0, 0, 0);
    if (!m_toolTipWindow)
        return;

    TOOLINFO info { };
    info.cbSize = sizeof(info);
    info.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
    info.uId = reinterpret_cast<UINT_PTR>(m_window);

    ::SendMessage(m_toolTipWindow, TTM_ADDTOOL, 0, reinterpret_cast<LPARAM>(&info));
    ::SendMessage(m_toolTipWindow, TTM_SETMAXTIPWIDTH, 0, kMaxToolTipWidth);
    ::SetWindowPos(m_toolTipWindow, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

void WebView::startTrackingMouseLeave()
{
    if (m_trackingMouseLeave)
        return;
    m_trackingMouseLeave = true;

    TRACKMOUSEEVENT trackMouseEvent;
    trackMouseEvent.cbSize = sizeof(TRACKMOUSEEVENT);
    trackMouseEvent.dwFlags = TME_LEAVE;
    trackMouseEvent.hwndTrack = m_window;

    ::TrackMouseEvent(&trackMouseEvent);
}

void WebView::stopTrackingMouseLeave()
{
    if (!m_trackingMouseLeave)
        return;
    m_trackingMouseLeave = false;

    TRACKMOUSEEVENT trackMouseEvent;
    trackMouseEvent.cbSize = sizeof(TRACKMOUSEEVENT);
    trackMouseEvent.dwFlags = TME_LEAVE | TME_CANCEL;
    trackMouseEvent.hwndTrack = m_window;

    ::TrackMouseEvent(&trackMouseEvent);
}

bool WebView::shouldInitializeTrackPointHack()
{
    static bool shouldCreateScrollbars;
    static bool hasRunTrackPointCheck;

    if (hasRunTrackPointCheck)
        return shouldCreateScrollbars;

    hasRunTrackPointCheck = true;
    constexpr auto trackPointKeys = WTF::toArray<const wchar_t*>({
        L"Software\\Lenovo\\TrackPoint",
        L"Software\\Lenovo\\UltraNav",
        L"Software\\Alps\\Apoint\\TrackPoint",
        L"Software\\Synaptics\\SynTPEnh\\UltraNavUSB",
        L"Software\\Synaptics\\SynTPEnh\\UltraNavPS2"
    });

    for (size_t i = 0; i < trackPointKeys.size(); ++i) {
        HKEY trackPointKey;
        int readKeyResult = ::RegOpenKeyExW(HKEY_CURRENT_USER, trackPointKeys[i], 0, KEY_READ, &trackPointKey);
        ::RegCloseKey(trackPointKey);
        if (readKeyResult == ERROR_SUCCESS) {
            shouldCreateScrollbars = true;
            return shouldCreateScrollbars;
        }
    }

    return shouldCreateScrollbars;
}

void WebView::close()
{
    if (m_window && !m_isBeingDestroyed)
        DestroyWindow(m_window);
}

IntPoint WebView::clientPointFromScreen(POINT point) const
{
    ::ScreenToClient(m_window, &point);
    float scale = m_page->intrinsicDeviceScaleFactor();
    return roundedIntPoint(FloatPoint(point.x / scale, point.y / scale));
}

IntPoint WebView::globalPointFromScreen(POINT point) const
{
    float scale = m_page->intrinsicDeviceScaleFactor();
    return roundedIntPoint(FloatPoint(point.x / scale, point.y / scale));
}

void WebView::startDrag(DragDataMap&& data, OptionSet<DragOperation> operationMask, RefPtr<ShareableBitmap>&& image, IntPoint hotspot)
{
    bool alreadyDragging = m_pendingDrag || m_isDragSource;
    m_pendingDrag = PendingDrag { WTF::move(data), operationMask, WTF::move(image), hotspot };
    if (!alreadyDragging)
        ::PostMessage(m_window, performDragMessage, 0, 0);
}

static void setDragImage(IDataObject* dataObject, const ShareableBitmap& image, IntPoint hotspot)
{
    auto size = image.size();
    auto bitmapInfo = BitmapInfo::create(size);
    void* pixels = nullptr;
    HBITMAP bitmap = ::CreateDIBSection(nullptr, &bitmapInfo, DIB_RGB_COLORS, &pixels, nullptr, 0);
    if (!bitmap)
        return;
    size_t rowLength = size.width() * 4;
    auto destination = unsafeMakeSpan(static_cast<uint8_t*>(pixels), rowLength * size.height());
    auto source = image.span();
    for (int y = 0; y < size.height(); ++y) // BitmapInfo::create() makes a bottom-up bitmap.
        memcpySpan(destination.subspan((size.height() - 1 - y) * rowLength, rowLength), source.subspan(y * image.bytesPerRow(), rowLength));

    COMPtr<IDragSourceHelper> helper;
    SHDRAGIMAGE dragImage { { size.width(), size.height() }, { hotspot.x(), hotspot.y() }, bitmap, CLR_NONE };
    if (FAILED(::CoCreateInstance(CLSID_DragDropHelper, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&helper))) || FAILED(helper->InitializeFromBitmap(&dragImage, dataObject)))
        ::DeleteObject(bitmap);
}

void WebView::performDrag()
{
    auto drag = std::exchange(m_pendingDrag, std::nullopt);
    if (!drag || m_isDragSource)
        return;

    Ref protectedThis { *this };
    RefPtr page = m_page;
    DWORD effect = DROPEFFECT_NONE;
    int button = ::GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON;
    if (::GetAsyncKeyState(button) & 0x8000) {
        auto dataObject = DragData::createDataObject(drag->data);
        if (drag->image)
            setDragImage(dataObject.get(), *drag->image, drag->hotspot);
        ::ReleaseCapture();
        m_isDragSource = true;
        auto dropSource = adoptCOM(new WebViewDropSource);
        DWORD allowedEffects = effectFromDragOperations(drag->operationMask);
        if (::DoDragDrop(dataObject.get(), dropSource.get(), allowedEffects, &effect) != DRAGDROP_S_DROP)
            effect = DROPEFFECT_NONE;
        m_isDragSource = false;
        m_pendingDrag = std::nullopt;
    }
    if (!m_window)
        return;

    POINT point { };
    ::GetCursorPos(&point);
    page->dragEnded(clientPointFromScreen(point), globalPointFromScreen(point), dragOperationsFromEffect(effect));
}

void WebView::closeInternal()
{
    m_dropTarget->detach();
    m_window = 0;
    m_compositingWindow = nullptr; // (destroyed with m_window)
    setParentWindow(0);
    m_page->close();
}

HCURSOR WebView::cursorToShow() const
{
    if (!m_page->hasRunningProcess())
        return 0;

    // We only show the override cursor if the default (arrow) cursor is showing.
    static HCURSOR arrowCursor = ::LoadCursor(0, IDC_ARROW);
    if (m_overrideCursor && m_webCoreCursor == arrowCursor)
        return m_overrideCursor;

    return m_webCoreCursor;
}

void WebView::setCursor(const WebCore::Cursor& cursor)
{
    if (!cursor.platformCursor()->nativeCursor())
        return;
    m_webCoreCursor = cursor.platformCursor()->nativeCursor();
    updateNativeCursor();
}

static WPARAM currentMouseKeyState()
{
    WPARAM state = 0;
    if (::GetKeyState(VK_LBUTTON) & 0x8000)
        state |= MK_LBUTTON;
    if (::GetKeyState(VK_MBUTTON) & 0x8000)
        state |= MK_MBUTTON;
    if (::GetKeyState(VK_RBUTTON) & 0x8000)
        state |= MK_RBUTTON;
    if (::GetKeyState(VK_SHIFT) & 0x8000)
        state |= MK_SHIFT;
    if (::GetKeyState(VK_CONTROL) & 0x8000)
        state |= MK_CONTROL;
    return state;
}

void WebView::beginPointerLock()
{
    if (m_isPointerLocked || !m_window)
        return;

    RAWINPUTDEVICE mouse { };
    mouse.usUsagePage = 0x01; // HID_USAGE_PAGE_GENERIC
    mouse.usUsage = 0x02; // HID_USAGE_GENERIC_MOUSE
    mouse.hwndTarget = m_window;
    if (!::RegisterRawInputDevices(&mouse, 1, sizeof(mouse)))
        return;

    POINT cursor { };
    ::GetCursorPos(&cursor);
    POINT screenCursor = cursor;
    ::ScreenToClient(m_window, &cursor);
    RECT client { };
    ::GetClientRect(m_window, &client);
    if (!::PtInRect(&client, cursor))
        cursor = { (client.left + client.right) / 2, (client.top + client.bottom) / 2 };

    m_pointerLockPoint = cursor;
    // Devices that report absolute positions are measured from here, so their first move counts.
    m_lastRawAbsolutePoint = screenCursor;
    m_isPointerLocked = true;
    clipCursorToView();
    ::SetCursor(nullptr);
}

void WebView::endPointerLock()
{
    if (!m_isPointerLocked)
        return;
    m_isPointerLocked = false;

    RAWINPUTDEVICE mouse { };
    mouse.usUsagePage = 0x01;
    mouse.usUsage = 0x02;
    mouse.dwFlags = RIDEV_REMOVE;
    ::RegisterRawInputDevices(&mouse, 1, sizeof(mouse));

    ::ClipCursor(nullptr);
    if (m_window) {
        POINT screenPoint = m_pointerLockPoint;
        ::ClientToScreen(m_window, &screenPoint);
        ::SetCursorPos(screenPoint.x, screenPoint.y);
        m_lastMouseScreenPoint = screenPoint;
    }
    if (m_lastCursorSet)
        ::SetCursor(m_lastCursorSet);
}

void WebView::clipCursorToView()
{
    RECT client { };
    ::GetClientRect(m_window, &client);
    ::MapWindowPoints(m_window, nullptr, reinterpret_cast<POINT*>(&client), 2);
    ::ClipCursor(&client);
}

LRESULT WebView::onRawInput(HWND hWnd, UINT, WPARAM, LPARAM lParam, bool& handled)
{
    // DefWindowProc must still see WM_INPUT to release the input's resources.
    handled = false;
    if (!m_isPointerLocked || !m_page)
        return 0;

    RAWINPUT input { };
    UINT size = sizeof(input);
    if (::GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT, &input, &size, sizeof(RAWINPUTHEADER)) == static_cast<UINT>(-1)
        || input.header.dwType != RIM_TYPEMOUSE)
        return 0;

    const RAWMOUSE& rawMouse = input.data.mouse;
    LONG deltaX = rawMouse.lLastX;
    LONG deltaY = rawMouse.lLastY;
    if (rawMouse.usFlags & MOUSE_MOVE_ABSOLUTE) {
        // Remote desktop sessions and pen tablets report positions; turn them into motion in
        // screen pixels.
        bool virtualDesktop = rawMouse.usFlags & MOUSE_VIRTUAL_DESKTOP;
        int width = ::GetSystemMetrics(virtualDesktop ? SM_CXVIRTUALSCREEN : SM_CXSCREEN);
        int height = ::GetSystemMetrics(virtualDesktop ? SM_CYVIRTUALSCREEN : SM_CYSCREEN);
        POINT point { MulDiv(rawMouse.lLastX, width, 65535), MulDiv(rawMouse.lLastY, height, 65535) };
        if (virtualDesktop) {
            // Screen coordinates, as GetCursorPos gives them.
            point.x += ::GetSystemMetrics(SM_XVIRTUALSCREEN);
            point.y += ::GetSystemMetrics(SM_YVIRTUALSCREEN);
        }
        deltaX = m_lastRawAbsolutePoint ? point.x - m_lastRawAbsolutePoint->x : 0;
        deltaY = m_lastRawAbsolutePoint ? point.y - m_lastRawAbsolutePoint->y : 0;
        m_lastRawAbsolutePoint = point;
    }
    if (!deltaX && !deltaY)
        return 0;

    float scale = m_page->intrinsicDeviceScaleFactor();
    LPARAM position = MAKELPARAM(m_pointerLockPoint.x, m_pointerLockPoint.y);
    m_page->handleMouseEvent(NativeWebMouseEvent::create(hWnd, WM_MOUSEMOVE, currentMouseKeyState(), position, false, scale, deltaX / scale, deltaY / scale));
    return 0;
}

void WebView::updateNativeCursor()
{
    m_lastCursorSet = cursorToShow();
    if (!m_lastCursorSet || m_isPointerLocked || m_cursorHiddenUntilMouseMoves)
        return;
    ::SetCursor(m_lastCursorSet);
}

// Lyra: a fullscreen video (and anything else styled -webkit-cursor-visibility: auto-hide) hides
// the cursor after a few seconds without mouse movement. WebCore's timer asked for it, but the
// Windows port ignored the request, so the cursor stayed over the playing video.
void WebView::setCursorHiddenUntilMouseMoves(bool hidden)
{
    if (m_cursorHiddenUntilMouseMoves == hidden)
        return;
    m_cursorHiddenUntilMouseMoves = hidden;
    POINT point;
    if (!::GetCursorPos(&point))
        return;
    HWND under = ::WindowFromPoint(point);
    if (!m_window || (under != m_window && !::IsChild(m_window, under)))
        return;
    if (hidden)
        ::SetCursor(nullptr);
    else if (m_lastCursorSet && !m_isPointerLocked)
        ::SetCursor(m_lastCursorSet);
}

void WebView::setOverrideCursor(HCURSOR overrideCursor)
{
    m_overrideCursor = overrideCursor;
    updateNativeCursor();
}

void WebView::setIsInWindow(bool isInWindow)
{
    m_isInWindow = isInWindow;
    if (m_page)
        m_page->activityStateDidChange(ActivityState::IsInWindow);
}

void WebView::setIsVisible(bool isVisible)
{
    m_isVisible = isVisible;
    if (m_page)
        m_page->activityStateDidChange(ActivityState::IsVisible);
}

bool WebView::isWindowActive()
{
    HWND activeWindow = ::GetActiveWindow();
    return (activeWindow && m_topLevelParentWindow == findTopLevelParentWindow(activeWindow));
}

bool WebView::isFocused()
{
    return ::GetFocus() == m_window;
}

bool WebView::isVisible()
{
    return m_isVisible;
}

bool WebView::isInWindow()
{
    return m_isInWindow;
}

void WebView::setScrollOffsetOnNextResize(const IntSize& scrollOffset)
{
    // The next time we get a WM_SIZE message, scroll by the specified amount in onSizeEvent().
    m_nextResizeScrollOffset = scrollOffset;
    m_nextResizeScrollOffset.scale(1 / m_page->intrinsicDeviceScaleFactor());
}

void WebView::setViewNeedsDisplay(const WebCore::Region& region)
{
    auto rect = region.bounds();
    rect.scale(m_page->intrinsicDeviceScaleFactor());
    const RECT viewRect(rect);
    ::InvalidateRect(m_window, &viewRect, true);
    if (m_compositingWindow)
        ::InvalidateRect(m_compositingWindow, &viewRect, true);
}

// Lyra: the GPU process draws the page into this child window instead of the view itself. Its
// frames reach DWM as a flip-model swap chain on the window (NativeWindow11Win32.cpp), and a window
// stays tied to its flip-model swap chain even after the process that made it is gone: the next GPU
// process cannot put a swap chain of its own on the window (CreateSwapChainForHwnd fails with
// E_ACCESSDENIED, and the blit-model one it falls back to never shows), so the page froze on its
// last frame after a GPU process crash. A new child window has no such tie. The child covers the
// view and takes no input: it is disabled (WindowFromPoint, and so OLE drag and drop, skips it, and
// mouse input over it goes to the view), hit testing passes through it (HTTRANSPARENT), and it paints
// what the view would paint until the GPU process draws.
HWND WebView::compositingWindow()
{
    if (m_usesOffscreenRendering || !m_window)
        return m_window;
    if (m_compositingWindow)
        return m_compositingWindow;

    static const bool registered = [] {
        WNDCLASSEX wcex { };
        wcex.cbSize = sizeof(wcex);
        wcex.lpfnWndProc = WebView::CompositingWindowProc;
        wcex.hInstance = instanceHandle();
        wcex.lpszClassName = kWebKit2CompositingWindowClassName;
        return !!::RegisterClassEx(&wcex);
    }();
    if (!registered)
        return m_window;

    RECT client { };
    ::GetClientRect(m_window, &client);
    m_compositingWindow = ::CreateWindowExW(WS_EX_NOPARENTNOTIFY, kWebKit2CompositingWindowClassName, nullptr, WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | WS_DISABLED,
        0, 0, client.right, client.bottom, m_window, nullptr, instanceHandle(), nullptr);
    if (!m_compositingWindow)
        return m_window;
    ::SetWindowLongPtr(m_compositingWindow, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    // Below the view's other children (the tooltip-tracking scroll bars of the TrackPoint hack).
    ::SetWindowPos(m_compositingWindow, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    return m_compositingWindow;
}

void WebView::gpuProcessDidExit()
{
    if (!m_compositingWindow)
        return;
    HWND oldWindow = std::exchange(m_compositingWindow, nullptr);
    m_willPresentAgain = false; // (its timer goes with the window)
    compositingWindow();
    ::DestroyWindow(oldWindow);
    if (RefPtr page = m_page)
        page->compositingWindowDidChange();
}

// (PrintWindow is over by then.)
static constexpr UINT_PTR presentAgainTimer = 1;
// Seen now and then right after a start: one more frame did not bring the page back. So there are later ones too.
static constexpr UINT presentAgainDelays[] = { 50, 400, 2000 };

LRESULT CALLBACK WebView::CompositingWindowProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    switch (message) {
    case WM_NCHITTEST:
        return HTTRANSPARENT;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT paintStruct;
        HDC hdc = ::BeginPaint(hWnd, &paintStruct);
        auto* view = reinterpret_cast<WebView*>(::GetWindowLongPtr(hWnd, GWLP_USERDATA));
        if (view && view->m_page && view->m_compositingWindow == hWnd) {
            FloatRect dirtyRect(paintStruct.rcPaint);
            dirtyRect.scale(1 / view->m_page->intrinsicDeviceScaleFactor());
            view->paint(hdc, enclosingIntRect(dirtyRect));
            // Lyra: any program can make a window paint itself with PrintWindow (screenshots, screen
            // recording, window switchers). That takes the last frame of a low integrity process, as
            // the GPU process is, off the screen until it presents another one: the page stayed black
            // until something on it changed.
            view->m_presentAgainStep = 0;
            if (!std::exchange(view->m_willPresentAgain, true))
                ::SetTimer(hWnd, presentAgainTimer, presentAgainDelays[0], nullptr);
        }
        ::EndPaint(hWnd, &paintStruct);
        return 0;
    }
    case WM_TIMER: {
        if (wParam != presentAgainTimer)
            break;
        ::KillTimer(hWnd, presentAgainTimer);
        auto* view = reinterpret_cast<WebView*>(::GetWindowLongPtr(hWnd, GWLP_USERDATA));
        if (view && view->m_compositingWindow == hWnd) {
            view->m_willPresentAgain = ++view->m_presentAgainStep < std::size(presentAgainDelays);
            if (view->m_willPresentAgain)
                ::SetTimer(hWnd, presentAgainTimer, presentAgainDelays[view->m_presentAgainStep], nullptr);
            if (RefPtr gpuProcess = GPUProcessProxy::singletonIfCreated())
                gpuProcess->send(Messages::GPUProcess::PresentWindowAgain(reinterpret_cast<uint64_t>(hWnd)), 0);
        }
        return 0;
    }
    case WM_PRINTCLIENT: {
        auto* view = reinterpret_cast<WebView*>(::GetWindowLongPtr(hWnd, GWLP_USERDATA));
        if (view && view->m_page && view->m_compositingWindow == hWnd) {
            RECT winRect;
            ::GetClientRect(hWnd, &winRect);
            view->paint(reinterpret_cast<HDC>(wParam), winRect);
        }
        return 0;
    }
    }
    return ::DefWindowProc(hWnd, message, wParam, lParam);
}

void WebView::didCommitLoadForMainFrame(bool useCustomRepresentation)
{
}

double WebView::customRepresentationZoomFactor()
{
    return 1;
}

void WebView::setCustomRepresentationZoomFactor(double)
{
}

void WebView::findStringInCustomRepresentation(const String&, FindOptions, unsigned)
{
}

void WebView::countStringMatchesInCustomRepresentation(const String&, FindOptions, unsigned)
{
}

HWND WebView::nativeWindow()
{
    return m_window;
}

// WebCore::WindowMessageListener

void WebView::windowReceivedMessage(HWND, UINT message, WPARAM wParam, LPARAM)
{
    switch (message) {
    case WM_NCACTIVATE:
        updateActiveStateSoon();
        break;
    case WM_SETTINGCHANGE:
        break;
    }
}

static Vector<wchar_t> truncatedString(const String& string)
{
    // Truncate tooltip texts because multiline mode of tooltip control does word-wrapping very slowly
    size_t maxLength = 1024;
    auto buffer = string.wideCharacters();
    if (buffer.size() > maxLength) {
        buffer[maxLength - 4] = L'.';
        buffer[maxLength - 3] = L'.';
        buffer[maxLength - 2] = L'.';
        buffer[maxLength - 1] = L'\0';
    }
    return buffer;
}

void WebView::setToolTip(const String& toolTip)
{
    if (!m_toolTipWindow)
        return;

    if (!toolTip.isEmpty()) {
        TOOLINFO info { };
        info.cbSize = sizeof(info);
        info.uFlags = TTF_IDISHWND;
        info.uId = reinterpret_cast<UINT_PTR>(nativeWindow());
        auto toolTipCharacters = truncatedString(toolTip); // Retain buffer long enough to make the SendMessage call
        info.lpszText = toolTipCharacters.mutableSpan().data();
        ::SendMessage(m_toolTipWindow, TTM_UPDATETIPTEXT, 0, reinterpret_cast<LPARAM>(&info));
    }

    ::SendMessage(m_toolTipWindow, TTM_ACTIVATE, !toolTip.isEmpty(), 0);
}

void WebView::setUsesOffscreenRendering(bool enabled)
{
    m_usesOffscreenRendering = enabled;
}

void WebView::setUseDarkAppearance(bool dark)
{
    if (m_useDarkAppearance == dark)
        return;
    m_useDarkAppearance = dark;
    if (RefPtr page = m_page)
        page->effectiveAppearanceDidChange();
}

bool WebView::usesOffscreenRendering() const
{
    return m_usesOffscreenRendering;
}

} // namespace WebKit
