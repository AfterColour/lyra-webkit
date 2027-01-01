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

#include "ColorControlSupportsAlpha.h"
#include "PickerWindowWin.h"
#include "WebColorPicker.h"
#include <WebCore/Color.h>

namespace WebKit {

class WebPageProxy;

class WebColorPickerWin final : public WebColorPicker, private PickerWindowWin {
public:
    static Ref<WebColorPickerWin> create(WebView& view, WebPageProxy& page, const WebCore::Color& color, ColorControlSupportsAlpha supportsAlpha, Vector<WebCore::Color>&& suggestions, std::optional<WebCore::FrameIdentifier> frameID)
    {
        return adoptRef(*new WebColorPickerWin(view, page, color, supportsAlpha, WTF::move(suggestions), frameID));
    }

    void ref() const final { WebColorPicker::ref(); }
    void deref() const final { WebColorPicker::deref(); }

private:
    WebColorPickerWin(WebView&, WebPageProxy&, const WebCore::Color&, ColorControlSupportsAlpha, Vector<WebCore::Color>&&, std::optional<WebCore::FrameIdentifier>);

    enum class Part : uint8_t { None, Field, Hue, Alpha, Swatch, Code };

    // WebColorPicker
    void endPicker() final;
    void setSelectedColor(const WebCore::Color&) final;
    void showColorPicker(const WebCore::Color&, const WebCore::IntRect&) final;
    void setUsesDarkAppearance(bool dark) final { setDark(dark); }

    // PickerWindowWin
    void dismiss() final { endPicker(); }
    void paint(Painter&) final;
    void mouseDown(WebCore::FloatPoint) final;
    void mouseMoved(WebCore::FloatPoint) final;
    void mouseUp(WebCore::FloatPoint) final;
    bool keyDown(unsigned) final;

    bool hasAlpha() const { return m_supportsAlpha == ColorControlSupportsAlpha::Yes; }
    WebCore::FloatRect fieldRect() const;
    WebCore::FloatRect hueRect() const;
    WebCore::FloatRect alphaRect() const;
    WebCore::FloatRect codeRect() const;
    WebCore::FloatRect swatchRect(int) const;
    float swatchesTop() const;

    void take(SkColor);
    SkColor color() const;
    void drag(WebCore::FloatPoint);
    void send();
    bool applyCode();

    ColorControlSupportsAlpha m_supportsAlpha;
    Vector<SkColor> m_swatches;
    SkColor m_initialColor { SK_ColorBLACK };
    SkColor m_sentColor { SK_ColorBLACK };
    float m_hue { 0 }; // 0 to 360
    float m_saturation { 0 };
    float m_value { 0 };
    float m_alpha { 1 };
    Part m_dragged { Part::None };
    std::optional<String> m_code; // While it is being typed.
};

} // namespace WebKit
