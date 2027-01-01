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

#include "PickerWindowWin.h"
#include "WebDataListSuggestionsDropdown.h"
#include <WebCore/DataListSuggestionInformation.h>

namespace WebKit {

class WebDataListSuggestionsDropdownWin final : public WebDataListSuggestionsDropdown, private PickerWindowWin {
public:
    static Ref<WebDataListSuggestionsDropdownWin> create(WebView& view, WebPageProxy& page)
    {
        return adoptRef(*new WebDataListSuggestionsDropdownWin(view, page));
    }

    void ref() const final { WebDataListSuggestionsDropdown::ref(); }
    void deref() const final { WebDataListSuggestionsDropdown::deref(); }

private:
    WebDataListSuggestionsDropdownWin(WebView&, WebPageProxy&);

    // WebDataListSuggestionsDropdown
    void platformShow(WebCore::DataListSuggestionInformation&&) final;
    void handleKeydownWithIdentifier(const String&) final;
    void close() final;

    // PickerWindowWin
    void dismiss() final { close(); }
    void paint(Painter&) final;
    void mouseDown(WebCore::FloatPoint) final;
    void mouseMoved(WebCore::FloatPoint) final;
    void mouseUp(WebCore::FloatPoint) final;
    void mouseLeft() final;
    void wheel(WebCore::FloatPoint, float) final;

    int rowAt(WebCore::FloatPoint) const;
    void scrollTo(float);
    void select(int);
    void choose(int);
    float contentHeight() const;
    float visibleHeight() const;
    WebCore::FloatRect thumbRect() const;

    Vector<WebCore::DataListSuggestion> m_suggestions;
    int m_selected { -1 };
    float m_offset { 0 };
    std::optional<float> m_thumbGrab;
};

} // namespace WebKit
