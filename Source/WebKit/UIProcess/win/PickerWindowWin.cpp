/*
 * Copyright (C) 2027 Lyra contributors.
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
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 * THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDERS OR CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF
 * THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "config.h"
#include "PickerWindowWin.h"

#include "WebKitDLL.h"
#include "WebPageProxy.h"
#include "WebView.h"
#include <WebCore/BitmapInfo.h>
#include <WebCore/HWndDC.h>
#include <dwmapi.h>
#include <windowsx.h>
#include <wtf/text/WTFString.h>

WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkCanvas.h>
#include <skia/core/SkPaint.h>
#include <skia/core/SkPathBuilder.h>
#include <skia/core/SkRRect.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END

namespace WebKit {
using namespace WebCore;

static constexpr auto pickerWindowClassName = L"WebKit2PickerWindowClass";
static constexpr UINT_PTR watchTimer = 1;
static constexpr int gapToControl = 4;

static PickerWindowWin* s_open;

PickerWindowWin* PickerWindowWin::openAt(HWND hostWindow)
{
    return s_open && s_open->m_host == hostWindow ? s_open : nullptr;
}

PickerWindowWin::PickerWindowWin(WebView& view)
    : m_host(view.window())
    , m_view(view)
{
}

PickerWindowWin::~PickerWindowWin()
{
    if (s_open == this)
        s_open = nullptr;
    if (m_window) {
        ::SetWindowLongPtr(m_window, GWLP_USERDATA, 0);
        ::DestroyWindow(m_window);
    }
}

auto PickerWindowWin::palette() const -> const Palette&
{
    static constexpr Palette light {
        SkColorSetRGB(255, 255, 255), SkColorSetRGB(27, 28, 32), SkColorSetRGB(89, 96, 107), SkColorSetRGB(178, 182, 190),
        SkColorSetRGB(238, 240, 243), SkColorSetRGB(222, 225, 230), SkColorSetRGB(38, 110, 220), SkColorSetRGB(255, 255, 255)
    };
    static constexpr Palette dark {
        SkColorSetRGB(41, 43, 48), SkColorSetRGB(236, 238, 242), SkColorSetRGB(166, 171, 180), SkColorSetRGB(98, 102, 110),
        SkColorSetRGB(60, 63, 70), SkColorSetRGB(68, 71, 78), SkColorSetRGB(88, 152, 255), SkColorSetRGB(16, 20, 28)
    };
    return m_dark ? dark : light;
}

HFONT PickerWindowWin::font(FontStyle style)
{
    auto& font = m_fonts[static_cast<size_t>(style)];
    if (!font) {
        float size = style == FontStyle::Small ? 11.5 : 13;
        int weight = style == FontStyle::Bold ? FW_SEMIBOLD : FW_NORMAL;
        font = adoptGDIObject(::CreateFontW(-std::lround(size * m_scale), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI"));
    }
    return font.get();
}

float PickerWindowWin::textWidth(const String& string, FontStyle style)
{
    m_scale = m_view.page()->intrinsicDeviceScaleFactor();
    HWndDC dc(m_host);
    HGDIOBJ oldFont = ::SelectObject(dc, font(style));
    auto characters = string.wideCharacters();
    SIZE size { };
    ::GetTextExtentPoint32W(dc, characters.span().data(), string.length(), &size);
    ::SelectObject(dc, oldFont);
    return size.cx / m_scale;
}

void PickerWindowWin::showAt(const IntRect& anchorInView, FloatSize size)
{
    if (s_open && s_open != this) {
        Ref previous = *s_open;
        previous->dismiss();
    }

    float scale = m_view.page()->intrinsicDeviceScaleFactor();
    if (scale != m_scale) {
        m_scale = scale;
        m_fonts = { };
    }
    m_size = size;

    FloatRect anchor { anchorInView };
    anchor.scale(m_scale);
    auto anchorInClient = enclosingIntRect(anchor);
    POINT origin { anchorInClient.x(), anchorInClient.y() };
    ::ClientToScreen(m_host, &origin);
    m_anchorOnScreen = { origin.x, origin.y, anchorInClient.width(), anchorInClient.height() };

    int width = std::lround(size.width() * m_scale);
    int height = std::lround(size.height() * m_scale);
    int gap = std::lround(gapToControl * m_scale);

    RECT anchorRect = m_anchorOnScreen;
    MONITORINFO monitor { sizeof(monitor), { }, { }, 0 };
    ::GetMonitorInfoW(::MonitorFromRect(&anchorRect, MONITOR_DEFAULTTONEAREST), &monitor);
    IntRect screen { monitor.rcWork };

    int y = m_anchorOnScreen.maxY() + gap;
    if (y + height > screen.maxY()) {
        int above = m_anchorOnScreen.y() - gap - height;
        y = above >= screen.y() ? above : std::max(screen.y(), screen.maxY() - height);
    }
    int x = std::clamp(m_anchorOnScreen.x(), screen.x(), std::max(screen.x(), screen.maxX() - width));

    if (!m_window) {
        static bool registered = [] {
            WNDCLASSEXW windowClass { };
            windowClass.cbSize = sizeof(windowClass);
            windowClass.style = CS_DROPSHADOW;
            windowClass.lpfnWndProc = windowProc;
            windowClass.hInstance = instanceHandle();
            windowClass.hCursor = ::LoadCursor(nullptr, IDC_ARROW);
            windowClass.lpszClassName = pickerWindowClassName;
            return !!::RegisterClassExW(&windowClass);
        }();
        UNUSED_VARIABLE(registered);

        m_window = ::CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, pickerWindowClassName, L"", WS_POPUP,
            x, y, width, height, m_host, nullptr, instanceHandle(), nullptr);
        if (!m_window)
            return;
        ::SetWindowLongPtr(m_window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));

        // Windows 11 rounds the corners and draws the border. Older versions refuse, and get a plain border.
        constexpr DWORD cornerPreference = 33;
        int rounded = 2;
        m_hasSystemBorder = SUCCEEDED(::DwmSetWindowAttribute(m_window, cornerPreference, &rounded, sizeof(rounded)));
    }

    constexpr DWORD useImmersiveDarkMode = 20;
    BOOL dark = m_dark;
    ::DwmSetWindowAttribute(m_window, useImmersiveDarkMode, &dark, sizeof(dark));

    ::GetWindowRect(m_host, &m_hostRect);
    s_open = this;
    m_isShown = true;
    m_mouseWasDown = true;
    ::SetWindowPos(m_window, HWND_TOP, x, y, width, height, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    ::SetTimer(m_window, watchTimer, 50, nullptr);
    repaint();
}

void PickerWindowWin::hideWindow()
{
    if (s_open == this)
        s_open = nullptr;
    if (!std::exchange(m_isShown, false))
        return;
    if (::GetCapture() == m_window)
        ::ReleaseCapture();
    ::KillTimer(m_window, watchTimer);
    ::ShowWindow(m_window, SW_HIDE);
}

void PickerWindowWin::repaint()
{
    if (m_window)
        ::InvalidateRect(m_window, nullptr, FALSE);
}

FloatPoint PickerWindowWin::pointFromClient(LPARAM lParam) const
{
    return { GET_X_LPARAM(lParam) / m_scale, GET_Y_LPARAM(lParam) / m_scale };
}

// The window has no focus of its own, so nobody tells it that the page under it moved or went away.
void PickerWindowWin::watchHost()
{
    RECT hostRect { };
    bool dismisses = !::IsWindow(m_host) || !::IsWindowVisible(m_host) || !::GetWindowRect(m_host, &hostRect) || !::EqualRect(&hostRect, &m_hostRect);

    // A click at a part of the application that does not take the focus either.
    bool mouseIsDown = (::GetAsyncKeyState(VK_LBUTTON) | ::GetAsyncKeyState(VK_RBUTTON)) & 0x8000;
    if (mouseIsDown && !m_mouseWasDown) {
        POINT cursor;
        if (::GetCursorPos(&cursor)) {
            HWND clicked = ::WindowFromPoint(cursor);
            if (clicked != m_window && clicked != m_host && !::IsChild(m_host, clicked))
                dismisses = true;
        }
    }
    m_mouseWasDown = mouseIsDown;

    if (dismisses)
        dismiss();
}

bool PickerWindowWin::handleHostMessage(UINT message, WPARAM wParam, LPARAM lParam)
{
    if (!m_isShown)
        return false;

    switch (message) {
    case WM_KEYDOWN: {
        if (::GetKeyState(VK_CONTROL) < 0 || ::GetKeyState(VK_MENU) < 0)
            return false;
        if (!keyDown(static_cast<unsigned>(wParam)))
            return false;
        MSG character;
        while (::PeekMessageW(&character, m_host, WM_CHAR, WM_DEADCHAR, PM_REMOVE)) { }
        return true;
    }
    case WM_LBUTTONDOWN:
    case WM_MBUTTONDOWN:
    case WM_RBUTTONDOWN: {
        POINT point { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        ::ClientToScreen(m_host, &point);
        if (!m_anchorOnScreen.contains(IntPoint { point }))
            dismiss();
        return false;
    }
    case WM_MOUSEWHEEL: {
        // Only with the focus: Windows may send the wheel here although the pointer is over the picker.
        POINT point { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        RECT window;
        if (::GetWindowRect(m_window, &window) && ::PtInRect(&window, point)) {
            wheelMessage(wParam, lParam);
            return true;
        }
        dismiss();
        return false;
    }
    case WM_KILLFOCUS:
    case WM_DESTROY:
        dismiss();
        return false;
    default:
        return false;
    }
}

void PickerWindowWin::wheelMessage(WPARAM wParam, LPARAM lParam)
{
    POINT point { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
    ::ScreenToClient(m_window, &point);
    wheel({ point.x / m_scale, point.y / m_scale }, static_cast<float>(GET_WHEEL_DELTA_WPARAM(wParam)) / WHEEL_DELTA);
}

LRESULT CALLBACK PickerWindowWin::windowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
    if (auto* picker = reinterpret_cast<PickerWindowWin*>(::GetWindowLongPtr(window, GWLP_USERDATA))) {
        // The system destroys the window together with the one of the application.
        if (message == WM_NCDESTROY) {
            ::SetWindowLongPtr(window, GWLP_USERDATA, 0);
            picker->m_window = nullptr;
            picker->m_isShown = false;
            if (s_open == picker)
                s_open = nullptr;
        } else {
            Ref protectedPicker = *picker;
            return protectedPicker->handleMessage(message, wParam, lParam);
        }
    }
    return ::DefWindowProcW(window, message, wParam, lParam);
}

LRESULT PickerWindowWin::handleMessage(UINT message, WPARAM wParam, LPARAM lParam)
{
    switch (message) {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT paintStruct;
        HDC dc = ::BeginPaint(m_window, &paintStruct);
        paintWindow(dc);
        ::EndPaint(m_window, &paintStruct);
        return 0;
    }
    case WM_PRINTCLIENT:
        paintWindow(reinterpret_cast<HDC>(wParam));
        return 0;
    case WM_TIMER:
        if (wParam == watchTimer && m_isShown)
            watchHost();
        return 0;
    case WM_LBUTTONDOWN:
        ::SetCapture(m_window);
        mouseDown(pointFromClient(lParam));
        return 0;
    case WM_LBUTTONUP:
        if (::GetCapture() == m_window)
            ::ReleaseCapture();
        mouseUp(pointFromClient(lParam));
        return 0;
    case WM_MOUSEMOVE:
        if (!m_tracksMouse) {
            TRACKMOUSEEVENT track { sizeof(track), TME_LEAVE, m_window, 0 };
            m_tracksMouse = ::TrackMouseEvent(&track);
        }
        mouseMoved(pointFromClient(lParam));
        return 0;
    case WM_MOUSELEAVE:
        m_tracksMouse = false;
        mouseLeft();
        return 0;
    case WM_MOUSEWHEEL:
        wheelMessage(wParam, lParam);
        return 0;
    default:
        return ::DefWindowProcW(m_window, message, wParam, lParam);
    }
}

void PickerWindowWin::paintWindow(HDC target)
{
    RECT client;
    ::GetClientRect(m_window, &client);
    IntSize size { client.right, client.bottom };
    if (size.isEmpty())
        return;

    // Shapes by Skia, text by GDI, into the same pixels.
    auto dc = adoptGDIObject(::CreateCompatibleDC(target));
    auto bitmapInfo = BitmapInfo::createBottomUp({ size.width(), size.height() });
    void* pixels = nullptr;
    auto bitmap = adoptGDIObject(::CreateDIBSection(target, &bitmapInfo, DIB_RGB_COLORS, &pixels, nullptr, 0));
    if (!dc || !bitmap || !pixels)
        return;
    HGDIOBJ oldBitmap = ::SelectObject(dc.get(), bitmap.get());
    HGDIOBJ oldFont = ::SelectObject(dc.get(), font(FontStyle::Regular));
    ::SetBkMode(dc.get(), TRANSPARENT);

    auto surface = SkSurfaces::WrapPixels(SkImageInfo::Make(size.width(), size.height(), kBGRA_8888_SkColorType, kPremul_SkAlphaType), pixels, size.width() * 4);
    if (surface) {
        auto& canvas = *surface->getCanvas();
        canvas.clear(palette().background);
        canvas.scale(m_scale, m_scale);
        Painter painter(dc.get(), canvas, *this);
        paint(painter);
        if (!m_hasSystemBorder)
            painter.stroke({ { }, m_size }, palette().line, 0);
        ::GdiFlush();
        ::BitBlt(target, 0, 0, size.width(), size.height(), dc.get(), 0, 0, SRCCOPY);
    }

    ::SelectObject(dc.get(), oldFont);
    ::SelectObject(dc.get(), oldBitmap);
}

static SkRect toSkRect(const FloatRect& rect)
{
    return SkRect::MakeXYWH(rect.x(), rect.y(), rect.width(), rect.height());
}

void PickerWindowWin::Painter::fill(const FloatRect& rect, SkColor color, float radius)
{
    ::GdiFlush();
    SkPaint paint;
    paint.setAntiAlias(true);
    paint.setColor(color);
    m_canvas.drawRoundRect(toSkRect(rect), radius, radius, paint);
}

void PickerWindowWin::Painter::stroke(const FloatRect& rect, SkColor color, float radius, float width)
{
    ::GdiFlush();
    SkPaint paint;
    paint.setAntiAlias(true);
    paint.setColor(color);
    paint.setStyle(SkPaint::kStroke_Style);
    paint.setStrokeWidth(width);
    auto inner = toSkRect(rect);
    inner.inset(width / 2, width / 2);
    m_canvas.drawRoundRect(inner, radius, radius, paint);
}

void PickerWindowWin::Painter::chevron(FloatPoint center, float size, int degrees, SkColor color)
{
    ::GdiFlush();
    SkPaint paint;
    paint.setAntiAlias(true);
    paint.setColor(color);
    paint.setStyle(SkPaint::kStroke_Style);
    paint.setStrokeWidth(1.5);
    paint.setStrokeCap(SkPaint::kRound_Cap);
    paint.setStrokeJoin(SkPaint::kRound_Join);
    SkPathBuilder path;
    path.moveTo(-size / 4, -size / 2);
    path.lineTo(size / 4, 0);
    path.lineTo(-size / 4, size / 2);
    m_canvas.save();
    m_canvas.translate(center.x(), center.y());
    m_canvas.rotate(degrees);
    m_canvas.drawPath(path.detach(), paint);
    m_canvas.restore();
}

void PickerWindowWin::Painter::text(const String& string, const FloatRect& rect, SkColor color, TextAlign align, FontStyle style)
{
    if (string.isEmpty())
        return;
    float scale = m_window.m_scale;
    RECT target {
        static_cast<LONG>(std::floor(rect.x() * scale)), static_cast<LONG>(std::floor(rect.y() * scale)),
        static_cast<LONG>(std::ceil(rect.maxX() * scale)), static_cast<LONG>(std::ceil(rect.maxY() * scale))
    };
    UINT format = DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS;
    if (align == TextAlign::Center)
        format |= DT_CENTER;
    else if (align == TextAlign::Right)
        format |= DT_RIGHT;
    ::SelectObject(m_dc, m_window.font(style));
    ::SetTextColor(m_dc, RGB(SkColorGetR(color), SkColorGetG(color), SkColorGetB(color)));
    auto characters = string.wideCharacters();
    ::DrawTextW(m_dc, characters.span().data(), string.length(), &target, format);
}

} // namespace WebKit
