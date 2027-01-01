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

#pragma once

#include <WebCore/FloatRect.h>
#include <WebCore/IntRect.h>
#include <windows.h>
#include <wtf/Forward.h>
#include <wtf/Noncopyable.h>
#include <wtf/win/GDIObject.h>

WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkColor.h>
#include <skia/core/SkSurface.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END

namespace WebKit {

class WebView;

// A small window at a form control: a list of suggestions, a calendar, a color palette.
// It never takes the focus. Everything here is in CSS pixels at a page zoom of 100 %.
class PickerWindowWin {
    WTF_MAKE_NONCOPYABLE(PickerWindowWin);
public:
    // The window that is open at this view, if any.
    static PickerWindowWin* openAt(HWND hostWindow);

    // The view asks here first: keys, wheel and clicks may belong to the picker, or close it.
    bool handleHostMessage(UINT message, WPARAM, LPARAM);

    virtual void dismiss() = 0;
    virtual void ref() const = 0;
    virtual void deref() const = 0;

protected:
    explicit PickerWindowWin(WebView&);
    virtual ~PickerWindowWin();

    struct Palette {
        SkColor background;
        SkColor text;
        SkColor secondaryText;
        SkColor disabledText;
        SkColor hover;
        SkColor line;
        SkColor accent;
        SkColor accentText;
    };

    enum class TextAlign : uint8_t { Left, Center, Right };
    enum class FontStyle : uint8_t { Regular, Bold, Small };

    class Painter {
    public:
        Painter(HDC dc, SkCanvas& canvas, PickerWindowWin& window)
            : m_dc(dc)
            , m_canvas(canvas)
            , m_window(window)
        {
        }

        void fill(const WebCore::FloatRect&, SkColor, float radius = 0);
        void stroke(const WebCore::FloatRect&, SkColor, float radius, float width = 1);
        void text(const String&, const WebCore::FloatRect&, SkColor, TextAlign = TextAlign::Left, FontStyle = FontStyle::Regular);
        // An arrow head, pointing to the left, the right or down.
        void chevron(WebCore::FloatPoint center, float size, int degrees, SkColor);
        // Scaled to CSS pixels already.
        SkCanvas& canvas() { return m_canvas; }

    private:
        HDC m_dc;
        SkCanvas& m_canvas;
        PickerWindowWin& m_window;
    };

    virtual void paint(Painter&) = 0;
    virtual void mouseDown(WebCore::FloatPoint) { }
    virtual void mouseMoved(WebCore::FloatPoint) { }
    virtual void mouseUp(WebCore::FloatPoint) { }
    virtual void mouseLeft() { }
    virtual void wheel(WebCore::FloatPoint, float /* notches, up is positive */) { }
    // True: the key was for the picker, and the page does not get it.
    virtual bool keyDown(unsigned /* virtual key */) { return false; }

    void showAt(const WebCore::IntRect& anchorInView, WebCore::FloatSize);
    void hideWindow();
    void repaint();
    bool isShown() const { return m_isShown; }
    void setDark(bool dark) { m_dark = dark; }
    const Palette& palette() const;
    float textWidth(const String&, FontStyle = FontStyle::Regular);
    WebCore::FloatSize size() const { return m_size; }

private:
    static LRESULT CALLBACK windowProc(HWND, UINT, WPARAM, LPARAM);
    LRESULT handleMessage(UINT, WPARAM, LPARAM);
    void paintWindow(HDC);
    void watchHost();
    HFONT font(FontStyle);
    WebCore::FloatPoint pointFromClient(LPARAM) const;
    void wheelMessage(WPARAM, LPARAM);

    HWND m_host { nullptr };
    HWND m_window { nullptr };
    WebView& m_view;
    WebCore::FloatSize m_size;
    WebCore::IntRect m_anchorOnScreen;
    RECT m_hostRect { };
    float m_scale { 1 };
    bool m_dark { false };
    bool m_isShown { false };
    bool m_tracksMouse { false };
    bool m_hasSystemBorder { false };
    bool m_mouseWasDown { false };
    std::array<GDIObject<HFONT>, 3> m_fonts;
};

} // namespace WebKit
