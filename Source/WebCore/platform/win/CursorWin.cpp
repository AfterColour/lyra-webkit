/*
 * Copyright (C) 2006 Samuel Weinig (sam.weinig@gmail.com)
 * Copyright (C) 2006, 2007, 2008, 2013 Apple Inc. All rights reserved.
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
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL APPLE INC. OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE. 
 */

#include "config.h"
#include "Cursor.h"

#include "BitmapInfo.h"
#include "HWndDC.h"
#include "IntPoint.h"
#include "NativeImage.h"
#include "NativeImageWin.h"
#include <wtf/win/GDIObject.h>

#if USE(SKIA)
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkCanvas.h>
#include <skia/core/SkPathBuilder.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END
#endif

#include <windows.h>

#define ALPHA_CURSORS

namespace WebCore {

SharedCursor::SharedCursor(HCURSOR nativeCursor)
    : m_nativeCursor(nativeCursor)
{
}

Ref<SharedCursor> SharedCursor::create(HCURSOR nativeCursor)
{
    return adoptRef(*new SharedCursor(nativeCursor));
}

SharedCursor::~SharedCursor()
{
    DestroyIcon(m_nativeCursor);
}

static Ref<SharedCursor> createSharedCursor(NativeImage& image, const IntPoint& hotSpot)
{
    auto cursorSize = image.size();
    BitmapInfo cursorImage = BitmapInfo::createBottomUp(cursorSize);

    HWndDC dc(0);
    auto workingDC = adoptGDIObject(::CreateCompatibleDC(dc));
    auto hCursor = adoptGDIObject(::CreateDIBSection(dc, &cursorImage, DIB_RGB_COLORS, nullptr, 0, 0));

    drawNativeImageIntoHBITMAP(image, hCursor.get());
    HBITMAP hOldBitmap = (HBITMAP)SelectObject(workingDC.get(), hCursor.get());
    SetBkMode(workingDC.get(), TRANSPARENT);
    SelectObject(workingDC.get(), hOldBitmap);

    Vector<unsigned char, 128> maskBits;
    maskBits.fill(0xff, (cursorSize.width() + 7) / 8 * cursorSize.height());
    auto hMask = adoptGDIObject(::CreateBitmap(cursorSize.width(), cursorSize.height(), 1, 1, maskBits.span().data()));

    ICONINFO ii;
    ii.fIcon = FALSE;
    ii.xHotspot = hotSpot.x();
    ii.yHotspot = hotSpot.y();
    ii.hbmMask = hMask.get();
    ii.hbmColor = hCursor.get();

    return SharedCursor::create(::CreateIconIndirect(&ii));
}

static Ref<SharedCursor> loadSharedCursor(HINSTANCE hInstance, LPCWSTR lpCursorName)
{
    return SharedCursor::create(::LoadCursorW(hInstance, lpCursorName));
}

// "cursor: none" (video players hide the pointer with it): a fully transparent cursor. A null
// HCURSOR would not do: WebView ignores it and keeps showing the previous cursor.
static Ref<SharedCursor> createBlankCursor()
{
    constexpr int size = 32;
    std::array<BYTE, size * size / 8> andMask;
    std::array<BYTE, size * size / 8> xorMask;
    andMask.fill(0xff);
    xorMask.fill(0);
    return SharedCursor::create(::CreateCursor(nullptr, 0, 0, size, size, andMask.data(), xorMask.data()));
}

static Ref<SharedCursor> loadCursorByName(StringView name, int x, int y)
{
    RefPtr nativeImage = NativeImage::createFromPlatformResource(name);
    if (!nativeImage)
        return loadSharedCursor(0, IDC_ARROW);

    return createSharedCursor(*nativeImage, determineHotSpot(nativeImage->size(), IntPoint { x, y }));
}

#if USE(SKIA)
// The autoscroll (middle button) cursors, drawn at the system DPI: the 15 px PNGs were hard to see
// on large or high-DPI screens. A white disc with a dark rim and four arrows; while the page
// scrolls, the arrows of the scroll direction are dark and the others pale.
enum PanArrow : unsigned { PanNorth = 1, PanEast = 2, PanSouth = 4, PanWest = 8, PanAll = 15 };

static Ref<SharedCursor> createPanCursor(unsigned activeArrows, bool neutral)
{
    const float scale = std::max(1.0f, ::GetDpiForSystem() / 96.0f);
    const int size = static_cast<int>(std::lround(32 * scale));
    const float c = size / 2.0f;
    const float radius = 13.0f * scale;

    BitmapInfo info = BitmapInfo::create(IntSize { size, size });   // top-down, as Skia writes it
    void* bits = nullptr;
    HWndDC dc(0);
    auto color = adoptGDIObject(::CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, 0, 0));
    if (!color || !bits)
        return loadSharedCursor(0, IDC_SIZEALL);
    memset(bits, 0, size * size * 4);

    auto canvas = SkCanvas::MakeRasterDirect(SkImageInfo::Make(size, size, kBGRA_8888_SkColorType, kPremul_SkAlphaType), bits, size * 4);
    if (canvas) {
        SkPaint paint;
        paint.setAntiAlias(true);
        paint.setColor(SkColorSetARGB(70, 0, 0, 0));                     // soft shadow
        canvas->drawCircle(c, c + 1.0f * scale, radius + 1.5f * scale, paint);
        paint.setColor(SK_ColorWHITE);
        canvas->drawCircle(c, c, radius, paint);
        paint.setStyle(SkPaint::kStroke_Style);
        paint.setStrokeWidth(1.6f * scale);
        paint.setColor(SkColorSetRGB(0x20, 0x20, 0x20));
        canvas->drawCircle(c, c, radius, paint);
        paint.setStyle(SkPaint::kFill_Style);
        canvas->drawCircle(c, c, 2.2f * scale, paint);                      // the centre

        const float tip = 10.0f * scale, base = 5.0f * scale, half = 3.8f * scale;
        const unsigned arrows[] = { PanNorth, PanEast, PanSouth, PanWest };
        for (unsigned i = 0; i < 4; ++i) {
            const bool active = neutral || (activeArrows & arrows[i]);
            paint.setColor(active ? SkColorSetRGB(0x20, 0x20, 0x20) : SkColorSetRGB(0xB4, 0xB4, 0xB4));
            canvas->save();
            canvas->translate(c, c);
            canvas->rotate(90.0f * i);
            SkPathBuilder arrow;
            arrow.moveTo(0, -tip);
            arrow.lineTo(half, -base);
            arrow.lineTo(-half, -base);
            arrow.close();
            canvas->drawPath(arrow.detach(), paint);
            canvas->restore();
        }
    }

    // Windows wants straight (not premultiplied) alpha in a 32-bit cursor.
    auto* p = static_cast<uint8_t*>(bits);
    for (int i = 0; i < size * size; ++i, p += 4) {
        if (const uint8_t a = p[3]; a && a < 255) {
            p[0] = static_cast<uint8_t>(std::min(255, p[0] * 255 / a));
            p[1] = static_cast<uint8_t>(std::min(255, p[1] * 255 / a));
            p[2] = static_cast<uint8_t>(std::min(255, p[2] * 255 / a));
        }
    }

    Vector<unsigned char, 128> maskBits;
    maskBits.fill(0xff, (size + 15) / 16 * 2 * size);
    auto mask = adoptGDIObject(::CreateBitmap(size, size, 1, 1, maskBits.span().data()));
    ICONINFO ii { };
    ii.fIcon = FALSE;
    ii.xHotspot = size / 2;
    ii.yHotspot = size / 2;
    ii.hbmMask = mask.get();
    ii.hbmColor = color.get();
    return SharedCursor::create(::CreateIconIndirect(&ii));
}
#endif

void Cursor::ensurePlatformCursor() const
{
    if (m_platformCursor)
        return;

#if USE(SKIA)
    switch (m_type) {
    case Type::MiddlePanning: m_platformCursor = createPanCursor(PanAll, true); return;
    case Type::NorthPanning: m_platformCursor = createPanCursor(PanNorth, false); return;
    case Type::NorthEastPanning: m_platformCursor = createPanCursor(PanNorth | PanEast, false); return;
    case Type::EastPanning: m_platformCursor = createPanCursor(PanEast, false); return;
    case Type::SouthEastPanning: m_platformCursor = createPanCursor(PanSouth | PanEast, false); return;
    case Type::SouthPanning: m_platformCursor = createPanCursor(PanSouth, false); return;
    case Type::SouthWestPanning: m_platformCursor = createPanCursor(PanSouth | PanWest, false); return;
    case Type::WestPanning: m_platformCursor = createPanCursor(PanWest, false); return;
    case Type::NorthWestPanning: m_platformCursor = createPanCursor(PanNorth | PanWest, false); return;
    default: break;
    }
#endif

    switch (m_type) {
    case Type::Pointer:
    case Type::Cell:
    case Type::ContextMenu:
    case Type::Alias:
    case Type::Copy:
    case Type::Grab:
    case Type::Grabbing:
        m_platformCursor = loadSharedCursor(0, IDC_ARROW);
        break;
    case Type::None:
        m_platformCursor = createBlankCursor();
        break;
    case Type::Cross:
        m_platformCursor = loadSharedCursor(0, IDC_CROSS);
        break;
    case Type::Hand:
        m_platformCursor = loadSharedCursor(0, IDC_HAND);
        break;
    case Type::IBeam:
        m_platformCursor = loadSharedCursor(0, IDC_IBEAM);
        break;
    case Type::Wait:
        m_platformCursor = loadSharedCursor(0, IDC_WAIT);
        break;
    case Type::Help:
        m_platformCursor = loadSharedCursor(0, IDC_HELP);
        break;
    case Type::Move:
        m_platformCursor = loadSharedCursor(0, IDC_SIZEALL);
        break;
    case Type::MiddlePanning:
        m_platformCursor = loadCursorByName("panIcon"_s, 8, 8);
        break;
    case Type::EastResize:
        m_platformCursor = loadSharedCursor(0, IDC_SIZEWE);
        break;
    case Type::EastPanning:
        m_platformCursor = loadCursorByName("panEastCursor"_s, 7, 7);
        break;
    case Type::NorthResize:
        m_platformCursor = loadSharedCursor(0, IDC_SIZENS);
        break;
    case Type::NorthPanning:
        m_platformCursor = loadCursorByName("panNorthCursor"_s, 7, 7);
        break;
    case Type::NorthEastResize:
        m_platformCursor = loadSharedCursor(0, IDC_SIZENESW);
        break;
    case Type::NorthEastPanning:
        m_platformCursor = loadCursorByName("panNorthEastCursor"_s, 7, 7);
        break;
    case Type::NorthWestResize:
        m_platformCursor = loadSharedCursor(0, IDC_SIZENWSE);
        break;
    case Type::NorthWestPanning:
        m_platformCursor = loadCursorByName("panNorthWestCursor"_s, 7, 7);
        break;
    case Type::SouthResize:
        m_platformCursor = loadSharedCursor(0, IDC_SIZENS);
        break;
    case Type::SouthPanning:
        m_platformCursor = loadCursorByName("panSouthCursor"_s, 7, 7);
        break;
    case Type::SouthEastResize:
        m_platformCursor = loadSharedCursor(0, IDC_SIZENWSE);
        break;
    case Type::SouthEastPanning:
        m_platformCursor = loadCursorByName("panSouthEastCursor"_s, 7, 7);
        break;
    case Type::SouthWestResize:
        m_platformCursor = loadSharedCursor(0, IDC_SIZENESW);
        break;
    case Type::SouthWestPanning:
        m_platformCursor = loadCursorByName("panSouthWestCursor"_s, 7, 7);
        break;
    case Type::WestResize:
        m_platformCursor = loadSharedCursor(0, IDC_SIZEWE);
        break;
    case Type::NorthSouthResize:
        m_platformCursor = loadSharedCursor(0, IDC_SIZENS);
        break;
    case Type::EastWestResize:
        m_platformCursor = loadSharedCursor(0, IDC_SIZEWE);
        break;
    case Type::WestPanning:
        m_platformCursor = loadCursorByName("panWestCursor"_s, 7, 7);
        break;
    case Type::NorthEastSouthWestResize:
        m_platformCursor = loadSharedCursor(0, IDC_SIZENESW);
        break;
    case Type::NorthWestSouthEastResize:
        m_platformCursor = loadSharedCursor(0, IDC_SIZENWSE);
        break;
    case Type::ColumnResize:
        // FIXME: Windows does not have a standard column resize cursor <rdar://problem/5018591>
        m_platformCursor = loadSharedCursor(0, IDC_SIZEWE);
        break;
    case Type::RowResize:
        // FIXME: Windows does not have a standard row resize cursor <rdar://problem/5018591>
        m_platformCursor = loadSharedCursor(0, IDC_SIZENS);
        break;
    case Type::VerticalText:
        m_platformCursor = loadCursorByName("verticalTextCursor"_s, 7, 7);
        break;
    case Type::Progress:
        m_platformCursor = loadSharedCursor(0, IDC_APPSTARTING);
        break;
    case Type::NoDrop:
    case Type::NotAllowed:
        m_platformCursor = loadSharedCursor(0, IDC_NO);
        break;
    case Type::ZoomIn:
        m_platformCursor = loadCursorByName("zoomInCursor"_s, 7, 7);
        break;
    case Type::ZoomOut:
        m_platformCursor = loadCursorByName("zoomOutCursor"_s, 7, 7);
        break;
    case Type::Custom:
        if (RefPtr image = m_image; image && !image->size().isEmpty())
            m_platformCursor = createSharedCursor(*image, m_hotSpot);
        else
            m_platformCursor = loadSharedCursor(0, IDC_ARROW);
        break;
    case Type::Invalid:
    default:
        ASSERT_NOT_REACHED();
        m_platformCursor = loadSharedCursor(0, IDC_ARROW);
        break;
    }
}

} // namespace WebCore
