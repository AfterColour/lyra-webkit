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
#include "WebDateTimePicker.h"
#include <WebCore/DateTimeChooserParameters.h>

namespace WebKit {

// The calendar for date, month and datetime-local fields, and the columns with hours and minutes.
class WebDateTimePickerWin final : public WebDateTimePicker, private PickerWindowWin {
public:
    static Ref<WebDateTimePickerWin> create(WebView& view, WebPageProxy& page)
    {
        return adoptRef(*new WebDateTimePickerWin(view, page));
    }

    void ref() const final { WebDateTimePicker::ref(); }
    void deref() const final { WebDateTimePicker::deref(); }

private:
    WebDateTimePickerWin(WebView&, WebPageProxy&);

    struct Day {
        int year { 0 };
        int month { 0 }; // 0 is January.
        int day { 1 };
        friend bool operator==(const Day&, const Day&) = default;
    };

    enum class Type : uint8_t { Date, Month, Time, DateTimeLocal };
    enum class CalendarView : uint8_t { Days, Months, Years };
    enum class Unit : uint8_t { Hour, Minute, Second, Meridiem };
    enum class Target : uint8_t { None, Previous, Next, Title, Cell, TimeRow, Clear, Today, Suggestion };

    struct Hit {
        Target target { Target::None };
        int index { 0 };
        int column { 0 };
        friend bool operator==(const Hit&, const Hit&) = default;
    };

    struct Column {
        Unit unit;
        Vector<int> values;
        Vector<String> labels;
        float offset { 0 };
    };

    // WebDateTimePicker
    void endPicker() final;
    void platformShowDateTimePicker(WebCore::DateTimeChooserParameters&&) final;

    // PickerWindowWin
    void dismiss() final { endPicker(); }
    void paint(Painter&) final;
    void mouseMoved(WebCore::FloatPoint) final;
    void mouseUp(WebCore::FloatPoint) final;
    void mouseLeft() final;
    void wheel(WebCore::FloatPoint, float) final;
    bool keyDown(unsigned) final;

    bool hasCalendar() const { return m_type != Type::Time; }
    bool hasTime() const { return m_type == Type::Time || m_type == Type::DateTimeLocal; }

    void readValue();
    void readLocale();
    void makeColumns();
    void revealTime(bool centered);
    String localeString(unsigned) const;

    static int64_t daysSinceEpoch(const Day&);
    static Day dayFromDaysSinceEpoch(int64_t);
    static int daysInMonth(int year, int month);
    Day firstCell() const;
    Day cellDay(int index) const;
    bool isAllowed(const Day&) const;
    bool isMonthAllowed(int year, int month) const;
    bool isYearAllowed(int year) const;
    bool isTimeAllowed(Unit, int) const;
    int timeValue(Unit) const;
    void setTimeValue(Unit, int);

    WebCore::FloatRect cellRect(int index) const;
    WebCore::FloatRect columnRect(int column) const;
    WebCore::FloatRect timeRowRect(int column, int row) const;
    WebCore::FloatRect clearRect();
    WebCore::FloatRect todayRect();
    WebCore::FloatRect suggestionRect(int) const;
    WebCore::FloatPoint arrowCenter(bool next) const;
    WebCore::FloatRect titleRect() const;
    float calendarWidth() const;
    float suggestionsTop() const;
    int visibleSuggestions() const;

    Hit hitTest(WebCore::FloatPoint);
    void activate(const Hit&);
    void page(int direction);
    void moveShown(int months);
    void chooseDay(const Day&, bool closes);
    void chooseMonth(int year, int month);
    void send(const String&);
    void sendValue();

    String titleText() const;
    void paintCalendar(Painter&);
    void paintTime(Painter&);

    WebCore::DateTimeChooserParameters m_parameters;
    Type m_type { Type::Date };
    CalendarView m_view { CalendarView::Days };
    Day m_shown; // The month that the calendar is at.
    Day m_cursor; // Where the arrow keys are.
    std::optional<Day> m_value;
    Day m_today;
    bool m_hasTimeValue { false };
    int m_hour { 0 };
    int m_minute { 0 };
    int m_second { 0 };
    int m_millisecond { 0 };
    bool m_usesMeridiem { false };
    int m_firstWeekday { 0 }; // 0 is Monday.
    Vector<Column> m_columns;
    Hit m_hovered;
    bool m_keyboard { false };
    int m_keyboardPart { 0 }; // 0 is the calendar, then the columns.
    String m_locale;
    String m_clearText;
    String m_todayText;
};

} // namespace WebKit
