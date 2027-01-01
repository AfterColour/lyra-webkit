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
#include "WebDataListSuggestionsDropdownWin.h"

#include "WebPageProxy.h"

namespace WebKit {
using namespace WebCore;

static constexpr float listPadding = 4;
static constexpr float rowHeight = 30;
static constexpr float textInset = 10;
static constexpr float labelGap = 20;
static constexpr int maximumVisibleRows = 9;
static constexpr float maximumWidth = 560;

WebDataListSuggestionsDropdownWin::WebDataListSuggestionsDropdownWin(WebView& view, WebPageProxy& page)
    : WebDataListSuggestionsDropdown(page)
    , PickerWindowWin(view)
{
}

float WebDataListSuggestionsDropdownWin::contentHeight() const
{
    return m_suggestions.size() * rowHeight;
}

float WebDataListSuggestionsDropdownWin::visibleHeight() const
{
    return std::min<size_t>(m_suggestions.size(), maximumVisibleRows) * rowHeight;
}

void WebDataListSuggestionsDropdownWin::platformShow(DataListSuggestionInformation&& information)
{
    if (information.suggestions.isEmpty()) {
        close();
        return;
    }

    m_suggestions = WTF::move(information.suggestions);
    m_selected = -1;
    m_offset = 0;
    m_thumbGrab = std::nullopt;
    setDark(information.useDarkAppearance);

    // Measuring thousands of rows is not worth it: the long ones end with dots.
    constexpr size_t rowsToMeasure = 200;
    float valueWidth = 0;
    float labelWidth = 0;
    for (size_t i = 0; i < std::min(m_suggestions.size(), rowsToMeasure); ++i) {
        valueWidth = std::max(valueWidth, textWidth(m_suggestions[i].value));
        if (!m_suggestions[i].label.isEmpty())
            labelWidth = std::max(labelWidth, textWidth(m_suggestions[i].label, FontStyle::Small) + labelGap);
    }
    float width = std::min(valueWidth + labelWidth + 2 * (textInset + listPadding) + 6, maximumWidth);
    width = std::max<float>({ width, static_cast<float>(information.elementRect.width()), 80 });
    showAt(information.elementRect, { std::ceil(width), visibleHeight() + 2 * listPadding });
}

void WebDataListSuggestionsDropdownWin::close()
{
    hideWindow();
    WebDataListSuggestionsDropdown::close();
}

void WebDataListSuggestionsDropdownWin::choose(int index)
{
    if (index < 0 || index >= static_cast<int>(m_suggestions.size()))
        return;
    if (RefPtr page = m_page.get())
        page->didSelectOption(m_suggestions[index].value, m_targetFrameID);
    close();
}

void WebDataListSuggestionsDropdownWin::handleKeydownWithIdentifier(const String& key)
{
    int count = m_suggestions.size();
    if (key == "Enter"_s) {
        if (m_selected >= 0)
            choose(m_selected);
        else
            close();
    } else if (key == "Up"_s)
        select(m_selected > 0 ? m_selected - 1 : count - 1);
    else if (key == "Down"_s)
        select(m_selected + 1 < count ? m_selected + 1 : 0);
}

void WebDataListSuggestionsDropdownWin::select(int index)
{
    m_selected = index;
    if (index >= 0) {
        float top = index * rowHeight;
        if (top < m_offset)
            scrollTo(top);
        else if (top + rowHeight > m_offset + visibleHeight())
            scrollTo(top + rowHeight - visibleHeight());
    }
    repaint();
}

void WebDataListSuggestionsDropdownWin::scrollTo(float offset)
{
    m_offset = std::clamp<float>(offset, 0, contentHeight() - visibleHeight());
    repaint();
}

int WebDataListSuggestionsDropdownWin::rowAt(FloatPoint point) const
{
    if (point.x() < 0 || point.x() >= size().width() || point.y() < listPadding || point.y() >= size().height() - listPadding)
        return -1;
    int row = (point.y() - listPadding + m_offset) / rowHeight;
    return row < static_cast<int>(m_suggestions.size()) ? row : -1;
}

FloatRect WebDataListSuggestionsDropdownWin::thumbRect() const
{
    if (contentHeight() <= visibleHeight())
        return { };
    float track = visibleHeight();
    float height = std::max<float>(24, track * visibleHeight() / contentHeight());
    float y = (track - height) * m_offset / (contentHeight() - visibleHeight());
    return { size().width() - 7, listPadding + y, 4, height };
}

void WebDataListSuggestionsDropdownWin::mouseDown(FloatPoint point)
{
    auto thumb = thumbRect();
    if (!thumb.isEmpty() && point.x() >= thumb.x() - 5)
        m_thumbGrab = point.y() >= thumb.y() && point.y() < thumb.maxY() ? point.y() - thumb.y() : thumb.height() / 2;
    mouseMoved(point);
}

void WebDataListSuggestionsDropdownWin::mouseMoved(FloatPoint point)
{
    if (m_thumbGrab) {
        float range = visibleHeight() - thumbRect().height();
        if (range > 0)
            scrollTo((point.y() - *m_thumbGrab - listPadding) / range * (contentHeight() - visibleHeight()));
        return;
    }
    if (int row = rowAt(point); row != m_selected) {
        m_selected = row;
        repaint();
    }
}

void WebDataListSuggestionsDropdownWin::mouseUp(FloatPoint point)
{
    if (std::exchange(m_thumbGrab, std::nullopt))
        return;
    choose(rowAt(point));
}

void WebDataListSuggestionsDropdownWin::mouseLeft()
{
    if (m_thumbGrab)
        return;
    m_selected = -1;
    repaint();
}

void WebDataListSuggestionsDropdownWin::wheel(FloatPoint point, float notches)
{
    scrollTo(m_offset - notches * 3 * rowHeight);
    m_selected = rowAt(point);
}

void WebDataListSuggestionsDropdownWin::paint(Painter& painter)
{
    auto& colors = palette();
    bool scrolls = contentHeight() > visibleHeight();
    float width = size().width() - 2 * listPadding - (scrolls ? 6 : 0);

    int first = m_offset / rowHeight;
    for (int i = first; i < static_cast<int>(m_suggestions.size()); ++i) {
        FloatRect row { listPadding, listPadding + i * rowHeight - m_offset, width, rowHeight };
        if (row.y() >= size().height() - listPadding)
            break;
        if (i == m_selected)
            painter.fill(row, colors.hover, 5);
        auto& suggestion = m_suggestions[i];
        FloatRect content { row.x() + textInset, row.y(), row.width() - 2 * textInset, row.height() };
        if (!suggestion.label.isEmpty()) {
            float labelWidth = std::min(textWidth(suggestion.label, FontStyle::Small), content.width() * 0.6f);
            painter.text(suggestion.label, { content.maxX() - labelWidth - 1, content.y(), labelWidth + 1, content.height() }, colors.secondaryText, TextAlign::Right, FontStyle::Small);
            content.setWidth(std::max<float>(0, content.width() - labelWidth - labelGap));
        }
        painter.text(suggestion.value, content, colors.text);
    }

    // Rows that are cut at the edges.
    painter.fill({ 0, 0, size().width(), listPadding }, colors.background);
    painter.fill({ 0, size().height() - listPadding, size().width(), listPadding }, colors.background);
    if (auto thumb = thumbRect(); !thumb.isEmpty())
        painter.fill(thumb, colors.disabledText, 2);
}

} // namespace WebKit
