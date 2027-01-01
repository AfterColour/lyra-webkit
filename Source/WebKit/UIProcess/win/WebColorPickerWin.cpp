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
#include "WebColorPickerWin.h"

#include "WebPageProxy.h"
#include <WebCore/ColorTypes.h>
#include <wtf/HexNumber.h>
#include <wtf/text/MakeString.h>
#include <wtf/text/StringToIntegerConversion.h>

WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkCanvas.h>
#include <skia/core/SkPaint.h>
#include <skia/effects/SkGradient.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END

namespace WebKit {
using namespace WebCore;

static constexpr float padding = 12;
static constexpr float contentWidth = 232;
static constexpr float fieldHeight = 150;
static constexpr float sliderHeight = 12;
static constexpr float codeHeight = 30;
static constexpr float gap = 12;
static constexpr int swatchesInRow = 8;
static constexpr int maximumSwatches = 32;
static constexpr float swatchSize = 22;

static SkColor toSkColor(const Color& color)
{
    auto [red, green, blue, alpha] = color.toColorTypeLossy<SRGBA<uint8_t>>().resolved();
    return SkColorSetARGB(alpha, red, green, blue);
}

static Color fromSkColor(SkColor color)
{
    return SRGBA<uint8_t> { static_cast<uint8_t>(SkColorGetR(color)), static_cast<uint8_t>(SkColorGetG(color)), static_cast<uint8_t>(SkColorGetB(color)), static_cast<uint8_t>(SkColorGetA(color)) };
}

WebColorPickerWin::WebColorPickerWin(WebView& view, WebPageProxy& page, const Color& color, ColorControlSupportsAlpha supportsAlpha, Vector<Color>&& suggestions, std::optional<FrameIdentifier> frameID)
    : WebColorPicker(&page.colorPickerClient(), frameID)
    , PickerWindowWin(view)
    , m_supportsAlpha(supportsAlpha)
{
    for (auto& suggestion : suggestions) {
        if (m_swatches.size() == maximumSwatches)
            break;
        m_swatches.append(toSkColor(suggestion));
    }
    if (m_swatches.isEmpty()) {
        m_swatches = {
            SkColorSetRGB(0, 0, 0), SkColorSetRGB(102, 102, 102), SkColorSetRGB(229, 57, 53), SkColorSetRGB(251, 140, 0),
            SkColorSetRGB(253, 216, 53), SkColorSetRGB(67, 160, 71), SkColorSetRGB(30, 136, 229), SkColorSetRGB(142, 36, 170),
            SkColorSetRGB(255, 255, 255), SkColorSetRGB(189, 189, 189), SkColorSetRGB(239, 154, 154), SkColorSetRGB(255, 204, 128),
            SkColorSetRGB(255, 245, 157), SkColorSetRGB(165, 214, 167), SkColorSetRGB(144, 202, 249), SkColorSetRGB(206, 147, 216)
        };
    }
    m_initialColor = toSkColor(color);
}

void WebColorPickerWin::take(SkColor color)
{
    std::array<SkScalar, 3> hsv { };
    SkColorToHSV(color, hsv.data());
    // Grey has no hue, and black no saturation: the handles stay where they were.
    if (hsv[1] && hsv[2])
        m_hue = hsv[0];
    if (hsv[2])
        m_saturation = hsv[1];
    m_value = hsv[2];
    m_alpha = hasAlpha() ? SkColorGetA(color) / 255.f : 1;
}

SkColor WebColorPickerWin::color() const
{
    std::array<SkScalar, 3> hsv { m_hue >= 360 ? 0 : m_hue, m_saturation, m_value };
    return SkHSVToColor(std::lround(m_alpha * 255), hsv.data());
}

void WebColorPickerWin::showColorPicker(const Color& color, const IntRect& rect)
{
    if (!client())
        return;
    m_initialColor = toSkColor(color);
    m_sentColor = m_initialColor;
    take(m_initialColor);
    m_code = std::nullopt;
    int rows = (m_swatches.size() + swatchesInRow - 1) / swatchesInRow;
    showAt(rect, { contentWidth + 2 * padding, swatchesTop() + rows * (swatchSize + 8) - 8 + padding });
}

// The page set another value.
void WebColorPickerWin::setSelectedColor(const Color& newColor)
{
    auto color = toSkColor(newColor);
    if (color == m_sentColor)
        return;
    m_sentColor = color;
    take(color);
    m_code = std::nullopt;
    repaint();
}

void WebColorPickerWin::endPicker()
{
    if (m_code && isShown())
        applyCode();
    hideWindow();
    WebColorPicker::endPicker();
}

void WebColorPickerWin::send()
{
    repaint();
    auto color = this->color();
    if (color == m_sentColor)
        return;
    m_sentColor = color;
    if (CheckedPtr client = this->client())
        client->didChooseColor(fromSkColor(color));
}

FloatRect WebColorPickerWin::fieldRect() const
{
    return { padding, padding, contentWidth, fieldHeight };
}

FloatRect WebColorPickerWin::hueRect() const
{
    return { padding, fieldRect().maxY() + gap, contentWidth, sliderHeight };
}

FloatRect WebColorPickerWin::alphaRect() const
{
    if (!hasAlpha())
        return { };
    return { padding, hueRect().maxY() + gap, contentWidth, sliderHeight };
}

FloatRect WebColorPickerWin::codeRect() const
{
    float top = (hasAlpha() ? alphaRect() : hueRect()).maxY() + gap;
    return { padding + codeHeight + 8, top, contentWidth - codeHeight - 8, codeHeight };
}

float WebColorPickerWin::swatchesTop() const
{
    return codeRect().maxY() + gap;
}

FloatRect WebColorPickerWin::swatchRect(int index) const
{
    float step = swatchSize + 8;
    return { padding + index % swatchesInRow * step, swatchesTop() + index / swatchesInRow * step, swatchSize, swatchSize };
}

void WebColorPickerWin::mouseDown(FloatPoint point)
{
    if (m_code)
        applyCode();

    auto slider = [&](FloatRect rect) {
        rect.inflate(FloatSize { 4, 5 });
        return rect.contains(point);
    };
    m_dragged = Part::None;
    if (fieldRect().contains(point))
        m_dragged = Part::Field;
    else if (slider(hueRect()))
        m_dragged = Part::Hue;
    else if (hasAlpha() && slider(alphaRect()))
        m_dragged = Part::Alpha;
    else if (codeRect().contains(point)) {
        m_code = emptyString();
        repaint();
    } else {
        for (size_t i = 0; i < m_swatches.size(); ++i) {
            if (swatchRect(i).contains(point)) {
                take(m_swatches[i]);
                send();
            }
        }
    }
    drag(point);
}

void WebColorPickerWin::drag(FloatPoint point)
{
    auto position = [&](const FloatRect& rect) {
        return std::clamp<float>((point.x() - rect.x()) / rect.width(), 0, 1);
    };
    switch (m_dragged) {
    case Part::Field:
        m_saturation = position(fieldRect());
        m_value = 1 - std::clamp<float>((point.y() - fieldRect().y()) / fieldHeight, 0, 1);
        break;
    case Part::Hue:
        m_hue = position(hueRect()) * 360;
        break;
    case Part::Alpha:
        m_alpha = position(alphaRect());
        break;
    default:
        return;
    }
    send();
}

void WebColorPickerWin::mouseMoved(FloatPoint point)
{
    drag(point);
}

void WebColorPickerWin::mouseUp(FloatPoint)
{
    m_dragged = Part::None;
}

bool WebColorPickerWin::applyCode()
{
    auto code = *std::exchange(m_code, std::nullopt);
    repaint();
    if (code.length() == 3)
        code = makeString(code[0], code[0], code[1], code[1], code[2], code[2]);
    if (code.length() != 6)
        return false;
    unsigned value = parseInteger<unsigned>(code, 16).value_or(0);
    take(SkColorSetA(value, std::lround(m_alpha * 255)));
    send();
    return true;
}

bool WebColorPickerWin::keyDown(unsigned key)
{
    auto typed = [&](char digit) {
        if (!m_code || m_code->length() == 6)
            m_code = emptyString();
        m_code = makeString(*m_code, digit);
        repaint();
        return true;
    };
    if ((key >= '0' && key <= '9') || (key >= 'A' && key <= 'F'))
        return typed(static_cast<char>(key));
    if (key >= VK_NUMPAD0 && key <= VK_NUMPAD9)
        return typed(static_cast<char>('0' + key - VK_NUMPAD0));

    bool fine = ::GetKeyState(VK_SHIFT) >= 0;
    float step = fine ? 0.01f : 0.1f;
    switch (key) {
    case VK_BACK:
        if (m_code)
            m_code = m_code->left(m_code->length() ? m_code->length() - 1 : 0);
        repaint();
        return true;
    case VK_LEFT:
        m_saturation = std::max<float>(0, m_saturation - step);
        break;
    case VK_RIGHT:
        m_saturation = std::min<float>(1, m_saturation + step);
        break;
    case VK_UP:
        m_value = std::min<float>(1, m_value + step);
        break;
    case VK_DOWN:
        m_value = std::max<float>(0, m_value - step);
        break;
    case VK_PRIOR:
        m_hue = std::min<float>(360, m_hue + (fine ? 2 : 20));
        break;
    case VK_NEXT:
        m_hue = std::max<float>(0, m_hue - (fine ? 2 : 20));
        break;
    case VK_RETURN:
    case VK_SPACE:
        endPicker();
        return true;
    case VK_ESCAPE:
        m_code = std::nullopt;
        take(m_initialColor);
        send();
        endPicker();
        return true;
    case VK_TAB:
        endPicker();
        return false;
    default:
        return false;
    }
    m_code = std::nullopt;
    send();
    return true;
}

static void fillWithGradient(SkCanvas& canvas, const FloatRect& rect, bool vertical, std::span<const SkColor4f> colors, float radius)
{
    std::array<SkPoint, 2> points {
        SkPoint::Make(rect.x(), rect.y()),
        vertical ? SkPoint::Make(rect.x(), rect.maxY()) : SkPoint::Make(rect.maxX(), rect.y())
    };
    SkPaint paint;
    paint.setAntiAlias(true);
    SkGradient gradient { SkGradient::Colors { SkSpan<const SkColor4f>(colors.data(), colors.size()), SkTileMode::kClamp }, { } };
    paint.setShader(SkShaders::LinearGradient(points.data(), gradient));
    canvas.drawRoundRect(SkRect::MakeXYWH(rect.x(), rect.y(), rect.width(), rect.height()), radius, radius, paint);
}

void WebColorPickerWin::paint(Painter& painter)
{
    auto& colors = palette();
    auto& canvas = painter.canvas();
    SkColor opaque = SkColorSetA(color(), 255);

    std::array<SkScalar, 3> pureHue { m_hue >= 360 ? 0 : m_hue, 1, 1 };
    SkColor hue = SkHSVToColor(pureHue.data());

    auto field = fieldRect();
    fillWithGradient(canvas, field, false, std::array { SkColors::kWhite, SkColor4f::FromColor(hue) }, 6);
    fillWithGradient(canvas, field, true, std::array { SkColors::kTransparent, SkColors::kBlack }, 6);

    auto handle = [&](FloatPoint center, float radius, SkColor inside) {
        FloatRect rect { center.x() - radius, center.y() - radius, 2 * radius, 2 * radius };
        painter.fill(rect, inside, radius);
        painter.stroke(rect, SK_ColorWHITE, radius, 2);
        rect.inflate(1);
        painter.stroke(rect, SkColorSetARGB(90, 0, 0, 0), radius + 1, 1);
    };
    handle({ field.x() + m_saturation * field.width(), field.y() + (1 - m_value) * field.height() }, 7, opaque);

    auto hueBar = hueRect();
    fillWithGradient(canvas, hueBar, false, std::array { SkColors::kRed, SkColors::kYellow, SkColors::kGreen, SkColors::kCyan, SkColors::kBlue, SkColors::kMagenta, SkColors::kRed }, sliderHeight / 2);
    handle({ hueBar.x() + m_hue / 360 * hueBar.width(), hueBar.y() + sliderHeight / 2 }, 8, hue);

    if (hasAlpha()) {
        auto bar = alphaRect();
        painter.fill(bar, colors.line, sliderHeight / 2);
        auto solid = SkColor4f::FromColor(opaque);
        auto clear = solid;
        clear.fA = 0;
        fillWithGradient(canvas, bar, false, std::array { clear, solid }, sliderHeight / 2);
        handle({ bar.x() + m_alpha * bar.width(), bar.y() + sliderHeight / 2 }, 8, opaque);
    }

    auto code = codeRect();
    FloatRect sample { padding, code.y(), codeHeight, codeHeight };
    painter.fill(sample, color(), 6);
    painter.stroke(sample, colors.line, 6);
    painter.stroke(code, m_code ? colors.accent : colors.line, 6, m_code ? 1.5 : 1);
    auto text = m_code ? *m_code : makeString(hex(SkColorGetR(opaque), 2, Lowercase), hex(SkColorGetG(opaque), 2, Lowercase), hex(SkColorGetB(opaque), 2, Lowercase));
    text = makeString('#', text.convertToASCIILowercase());
    painter.text(text, { code.x() + 10, code.y(), code.width() - 20, code.height() }, colors.text);
    if (m_code)
        painter.fill({ code.x() + 11 + textWidth(text), code.y() + 7, 1, code.height() - 14 }, colors.text);
    else if (hasAlpha())
        painter.text(makeString(std::lround(m_alpha * 100), '%'), { code.x() + 10, code.y(), code.width() - 20, code.height() }, colors.secondaryText, TextAlign::Right);

    for (size_t i = 0; i < m_swatches.size(); ++i) {
        auto rect = swatchRect(i);
        painter.fill(rect, m_swatches[i], 5);
        painter.stroke(rect, colors.line, 5);
        if (m_swatches[i] == color()) {
            rect.inflate(3);
            painter.stroke(rect, colors.accent, 7, 1.5);
        }
    }
}

} // namespace WebKit
