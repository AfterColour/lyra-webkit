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
#include "WebDateTimePickerWin.h"

#include "WebPageProxy.h"
#include <WebCore/DateComponents.h>
#include <wtf/text/MakeString.h>
#include <wtf/text/StringToIntegerConversion.h>

namespace WebKit {
using namespace WebCore;

static constexpr float padding = 10;
static constexpr float cellWidth = 36;
static constexpr float cellHeight = 32;
static constexpr float headerHeight = 34;
static constexpr float weekdayHeight = 24;
static constexpr float footerHeight = 36;
static constexpr float columnWidth = 54;
static constexpr float timeRowHeight = 30;
static constexpr float suggestionHeight = 30;
static constexpr int maximumSuggestions = 6;
static constexpr double millisecondsPerDay = 86400000;
static constexpr double millisecondsPerHour = 3600000;
static constexpr double millisecondsPerMinute = 60000;

struct PickerWords {
    ASCIILiteral language;
    const char16_t* clear;
    const char16_t* today;
};

// Windows has the names of months and days in every language, but not these two words.
static constexpr std::array pickerWords {
    PickerWords { "en"_s, u"Clear", u"Today" },
    PickerWords { "ru"_s, u"Очистить", u"Сегодня" },
    PickerWords { "uk"_s, u"Очистити", u"Сьогодні" },
    PickerWords { "de"_s, u"Löschen", u"Heute" },
    PickerWords { "fr"_s, u"Effacer", u"Aujourd’hui" },
    PickerWords { "es"_s, u"Borrar", u"Hoy" },
    PickerWords { "it"_s, u"Cancella", u"Oggi" },
    PickerWords { "pt"_s, u"Limpar", u"Hoje" },
    PickerWords { "pl"_s, u"Wyczyść", u"Dzisiaj" },
    PickerWords { "nl"_s, u"Wissen", u"Vandaag" },
    PickerWords { "cs"_s, u"Vymazat", u"Dnes" },
    PickerWords { "tr"_s, u"Temizle", u"Bugün" },
    PickerWords { "zh"_s, u"清除", u"今天" },
    PickerWords { "ja"_s, u"クリア", u"今日" },
    PickerWords { "ko"_s, u"지우기", u"오늘" },
};

WebDateTimePickerWin::WebDateTimePickerWin(WebView& view, WebPageProxy& page)
    : WebDateTimePicker(page)
    , PickerWindowWin(view)
{
}

int64_t WebDateTimePickerWin::daysSinceEpoch(const Day& date)
{
    // The proleptic Gregorian calendar, with years that start in March.
    int64_t year = date.month < 2 ? date.year - 1 : date.year;
    int64_t era = (year >= 0 ? year : year - 399) / 400;
    int64_t yearOfEra = year - era * 400;
    int64_t dayOfYear = (153 * ((date.month + 10) % 12) + 2) / 5 + date.day - 1;
    return era * 146097 + yearOfEra * 365 + yearOfEra / 4 - yearOfEra / 100 + dayOfYear - 719468;
}

auto WebDateTimePickerWin::dayFromDaysSinceEpoch(int64_t days) -> Day
{
    days += 719468;
    int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    int64_t dayOfEra = days - era * 146097;
    int64_t yearOfEra = (dayOfEra - dayOfEra / 1460 + dayOfEra / 36524 - dayOfEra / 146096) / 365;
    int64_t dayOfYear = dayOfEra - (365 * yearOfEra + yearOfEra / 4 - yearOfEra / 100);
    int64_t shiftedMonth = (5 * dayOfYear + 2) / 153;
    int month = (shiftedMonth + 2) % 12;
    return { static_cast<int>(yearOfEra + era * 400 + (month < 2 ? 1 : 0)), month, static_cast<int>(dayOfYear - (153 * shiftedMonth + 2) / 5 + 1) };
}

int WebDateTimePickerWin::daysInMonth(int year, int month)
{
    Day next = month == 11 ? Day { year + 1, 0, 1 } : Day { year, month + 1, 1 };
    return daysSinceEpoch(next) - daysSinceEpoch({ year, month, 1 });
}

String WebDateTimePickerWin::localeString(unsigned type) const
{
    std::array<wchar_t, 128> buffer { };
    auto locale = m_locale.wideCharacters();
    int length = ::GetLocaleInfoEx(locale.span().data(), type, buffer.data(), buffer.size());
    return length > 1 ? String(buffer.data(), length - 1) : String();
}

void WebDateTimePickerWin::readLocale()
{
    m_locale = m_parameters.locale;
    if (m_locale.isEmpty() || !::IsValidLocaleName(m_locale.wideCharacters().span().data()))
        m_locale = "en-US"_s;
    m_firstWeekday = parseInteger<int>(localeString(LOCALE_IFIRSTDAYOFWEEK)).value_or(0) % 7;
    m_usesMeridiem = localeString(LOCALE_ITIME) == "0"_s;

    m_clearText = "Clear"_s;
    m_todayText = "Today"_s;
    for (auto& words : pickerWords) {
        if (m_locale.startsWithIgnoringASCIICase(words.language)) {
            m_clearText = String(unsafeSpan(words.clear));
            m_todayText = String(unsafeSpan(words.today));
        }
    }
}

int WebDateTimePickerWin::timeValue(Unit unit) const
{
    switch (unit) {
    case Unit::Hour:
        return m_usesMeridiem ? m_hour % 12 : m_hour;
    case Unit::Minute:
        return m_minute;
    case Unit::Second:
        return m_second;
    case Unit::Meridiem:
        return m_hour / 12;
    }
    return 0;
}

void WebDateTimePickerWin::setTimeValue(Unit unit, int value)
{
    switch (unit) {
    case Unit::Hour:
        m_hour = m_usesMeridiem ? m_hour / 12 * 12 + value : value;
        break;
    case Unit::Minute:
        m_minute = value;
        break;
    case Unit::Second:
        m_second = value;
        break;
    case Unit::Meridiem:
        m_hour = m_hour % 12 + value * 12;
        break;
    }
    m_hasTimeValue = true;
}

void WebDateTimePickerWin::readValue()
{
    SYSTEMTIME now;
    ::GetLocalTime(&now);
    m_today = { now.wYear, now.wMonth - 1, now.wDay };

    std::optional<DateComponents> date;
    switch (m_type) {
    case Type::Date:
        date = DateComponents::fromParsingDate(m_parameters.currentValue);
        break;
    case Type::Month:
        date = DateComponents::fromParsingMonth(m_parameters.currentValue);
        break;
    case Type::Time:
        date = DateComponents::fromParsingTime(m_parameters.currentValue);
        break;
    case Type::DateTimeLocal:
        date = DateComponents::fromParsingDateTimeLocal(m_parameters.currentValue);
        break;
    }

    m_value = std::nullopt;
    m_hasTimeValue = false;
    if (date) {
        if (hasCalendar())
            m_value = Day { date->fullYear(), date->month(), m_type == Type::Month ? 1 : date->monthDay() };
        if (hasTime()) {
            m_hour = date->hour();
            m_minute = date->minute();
            m_second = date->second();
            m_millisecond = date->millisecond();
            m_hasTimeValue = true;
        }
    } else if (hasTime()) {
        // What a click at a day takes: the present time, as the steps of the field allow.
        m_hour = now.wHour;
        m_minute = now.wMinute;
        m_second = 0;
        m_millisecond = 0;
    }

    if (m_value)
        m_cursor = *m_value;
    else {
        // The nearest day that can be chosen.
        double unit = m_type == Type::Month ? 1 : millisecondsPerDay;
        double today = m_type == Type::Month ? (m_today.year - 1970) * 12 + m_today.month : daysSinceEpoch(m_today);
        double nearest = today;
        if (m_parameters.minimum <= m_parameters.maximum)
            nearest = std::clamp(today, std::ceil(m_parameters.minimum / unit), std::max(std::ceil(m_parameters.minimum / unit), std::floor(m_parameters.maximum / unit)));
        if (m_type == Type::Month) {
            int months = nearest + 1970 * 12;
            m_cursor = { months / 12, months % 12, 1 };
        } else if (m_type != Type::Time)
            m_cursor = dayFromDaysSinceEpoch(nearest);
    }
}

void WebDateTimePickerWin::makeColumns()
{
    m_columns.clear();
    if (!hasTime())
        return;

    // Only the steps that repeat every hour make a shorter list.
    auto allowed = [&](double unit, int count) {
        Vector<int> values;
        double step = m_parameters.step;
        bool filters = step >= unit && step < unit * count && !std::fmod(unit * count, step);
        for (int i = 0; i < count; ++i) {
            if (!filters || std::abs(std::remainder(i * unit - m_parameters.stepBase, step)) < 0.5)
                values.append(i);
        }
        return values;
    };
    auto labels = [](const Vector<int>& values) {
        return values.map([](int value) {
            return makeString(pad('0', 2, value));
        });
    };

    Column hours { Unit::Hour, { }, { } };
    for (int i = 0; i < (m_usesMeridiem ? 12 : 24); ++i) {
        hours.values.append(i);
        hours.labels.append(makeString(pad('0', 2, m_usesMeridiem && !i ? 12 : i)));
    }
    m_columns.append(WTF::move(hours));

    auto minutes = allowed(millisecondsPerMinute, 60);
    if (minutes.isEmpty())
        minutes.append(0);
    if (!m_hasTimeValue) {
        int past = minutes.first();
        for (int minute : minutes) {
            if (minute <= m_minute)
                past = minute;
        }
        m_minute = past;
    }
    auto minuteLabels = labels(minutes);
    m_columns.append({ Unit::Minute, WTF::move(minutes), WTF::move(minuteLabels) });

    if (m_parameters.hasSecondField) {
        auto seconds = allowed(1000, 60);
        if (seconds.isEmpty())
            seconds.append(0);
        auto secondLabels = labels(seconds);
        m_columns.append({ Unit::Second, WTF::move(seconds), WTF::move(secondLabels) });
    }

    if (m_usesMeridiem) {
        auto morning = localeString(LOCALE_SAM);
        auto evening = localeString(LOCALE_SPM);
        m_columns.append({ Unit::Meridiem, { 0, 1 }, { morning.isEmpty() ? "AM"_str : morning, evening.isEmpty() ? "PM"_str : evening } });
    }
}

void WebDateTimePickerWin::platformShowDateTimePicker(DateTimeChooserParameters&& parameters)
{
    bool isUpdate = isShown();
    m_parameters = WTF::move(parameters);
    if (m_parameters.type == "month"_s)
        m_type = Type::Month;
    else if (m_parameters.type == "time"_s)
        m_type = Type::Time;
    else if (m_parameters.type == "datetime-local"_s)
        m_type = Type::DateTimeLocal;
    else if (m_parameters.type == "date"_s)
        m_type = Type::Date;
    else {
        endPicker();
        return;
    }

    auto oldValue = m_value;
    readLocale();
    readValue();

    if (isUpdate) {
        // The value changed in the field, or by a click here.
        if (m_parameters.wasActivatedByKeyboard)
            m_keyboard = true;
        if (m_value != oldValue)
            m_shown = m_cursor;
        revealTime(false);
        repaint();
        return;
    }

    makeColumns();
    m_shown = m_cursor;
    m_view = m_type == Type::Month ? CalendarView::Months : CalendarView::Days;
    m_keyboard = m_parameters.wasActivatedByKeyboard;
    m_keyboardPart = hasCalendar() ? 0 : 1;
    m_hovered = { };
    setDark(m_parameters.useDarkAppearance);

    float width = 2 * padding;
    if (hasCalendar())
        width += calendarWidth();
    if (hasTime())
        width += m_columns.size() * columnWidth + (hasCalendar() ? padding : 0);
    float height = suggestionsTop() + visibleSuggestions() * suggestionHeight + (visibleSuggestions() ? padding : 0);
    showAt(m_parameters.anchorRectInMainFrameView, { width, height });
    revealTime(true);
}

void WebDateTimePickerWin::endPicker()
{
    hideWindow();
    WebDateTimePicker::endPicker();
}

// Layout

float WebDateTimePickerWin::calendarWidth() const
{
    return 7 * cellWidth;
}

float WebDateTimePickerWin::suggestionsTop() const
{
    if (!hasCalendar())
        return padding + 7 * timeRowHeight + footerHeight + 4;
    return padding + headerHeight + weekdayHeight + 6 * cellHeight + footerHeight + 4;
}

int WebDateTimePickerWin::visibleSuggestions() const
{
    return std::min<size_t>(m_parameters.suggestionValues.size(), maximumSuggestions);
}

FloatRect WebDateTimePickerWin::suggestionRect(int index) const
{
    return { padding, suggestionsTop() + index * suggestionHeight, size().width() - 2 * padding, suggestionHeight };
}

FloatRect WebDateTimePickerWin::titleRect() const
{
    return { padding, padding, calendarWidth() - 72, headerHeight - 4 };
}

FloatPoint WebDateTimePickerWin::arrowCenter(bool next) const
{
    return { padding + calendarWidth() - (next ? 17 : 51), padding + (headerHeight - 4) / 2 };
}

FloatRect WebDateTimePickerWin::cellRect(int index) const
{
    if (m_view == CalendarView::Days)
        return { padding + index % 7 * cellWidth, padding + headerHeight + weekdayHeight + index / 7 * cellHeight, cellWidth, cellHeight };
    float width = calendarWidth() / 3;
    float height = (weekdayHeight + 6 * cellHeight) / 4;
    return { padding + index % 3 * width, padding + headerHeight + index / 3 * height, width, height };
}

FloatRect WebDateTimePickerWin::columnRect(int column) const
{
    float x = hasCalendar() ? 2 * padding + calendarWidth() : padding;
    return { x + column * columnWidth, padding, columnWidth, suggestionsTop() - 2 * padding - footerHeight + 6 };
}

FloatRect WebDateTimePickerWin::timeRowRect(int column, int row) const
{
    auto rect = columnRect(column);
    return { rect.x() + 2, rect.y() + row * timeRowHeight - m_columns[column].offset, rect.width() - 4, timeRowHeight };
}

FloatRect WebDateTimePickerWin::clearRect()
{
    if (m_parameters.required)
        return { };
    return { padding, suggestionsTop() - footerHeight, textWidth(m_clearText) + 20, footerHeight - 6 };
}

FloatRect WebDateTimePickerWin::todayRect()
{
    if (!hasCalendar())
        return { };
    float width = textWidth(m_todayText) + 20;
    return { padding + calendarWidth() - width, suggestionsTop() - footerHeight, width, footerHeight - 6 };
}

auto WebDateTimePickerWin::firstCell() const -> Day
{
    auto first = daysSinceEpoch({ m_shown.year, m_shown.month, 1 });
    int weekday = ((first + 3) % 7 + 7) % 7; // 1970-01-01 was a Thursday.
    return dayFromDaysSinceEpoch(first - (weekday - m_firstWeekday + 7) % 7);
}

auto WebDateTimePickerWin::cellDay(int index) const -> Day
{
    switch (m_view) {
    case CalendarView::Days:
        return dayFromDaysSinceEpoch(daysSinceEpoch(firstCell()) + index);
    case CalendarView::Months:
        return { m_shown.year, index, 1 };
    case CalendarView::Years:
        return { m_shown.year - m_shown.year % 12 + index, m_shown.month, 1 };
    }
    return { };
}

bool WebDateTimePickerWin::isAllowed(const Day& day) const
{
    if (day.year < 1 || day.year > 9999)
        return false;
    double start = daysSinceEpoch(day) * millisecondsPerDay;
    double end = m_type == Type::DateTimeLocal ? start + millisecondsPerDay - 1 : start;
    if (end < m_parameters.minimum || start > m_parameters.maximum)
        return false;
    if (m_type == Type::Date && m_parameters.step > millisecondsPerDay)
        return std::abs(std::remainder(start - m_parameters.stepBase, m_parameters.step)) < 1;
    return true;
}

bool WebDateTimePickerWin::isMonthAllowed(int year, int month) const
{
    if (year < 1 || year > 9999)
        return false;
    if (m_type != Type::Month) {
        double start = daysSinceEpoch({ year, month, 1 }) * millisecondsPerDay;
        double end = daysSinceEpoch({ year, month, daysInMonth(year, month) }) * millisecondsPerDay + millisecondsPerDay - 1;
        return end >= m_parameters.minimum && start <= m_parameters.maximum;
    }
    double months = (year - 1970) * 12 + month;
    if (months < m_parameters.minimum || months > m_parameters.maximum)
        return false;
    return m_parameters.step <= 1 || std::abs(std::remainder(months - m_parameters.stepBase, m_parameters.step)) < 0.01;
}

bool WebDateTimePickerWin::isYearAllowed(int year) const
{
    if (year < 1 || year > 9999)
        return false;
    for (int month = 0; month < 12; ++month) {
        if (isMonthAllowed(year, month))
            return true;
    }
    return false;
}

bool WebDateTimePickerWin::isTimeAllowed(Unit unit, int value) const
{
    // A minimum later than the maximum is a range over midnight.
    if (m_type != Type::Time || m_parameters.minimum > m_parameters.maximum)
        return true;
    double start;
    double length;
    if (unit == Unit::Hour) {
        start = (m_usesMeridiem ? m_hour / 12 * 12 + value : value) * millisecondsPerHour;
        length = millisecondsPerHour;
    } else if (unit == Unit::Minute) {
        start = m_hour * millisecondsPerHour + value * millisecondsPerMinute;
        length = millisecondsPerMinute;
    } else
        return true;
    return start + length > m_parameters.minimum && start <= m_parameters.maximum;
}

void WebDateTimePickerWin::revealTime(bool centered)
{
    for (size_t i = 0; i < m_columns.size(); ++i) {
        auto& column = m_columns[i];
        size_t row = column.values.find(timeValue(column.unit));
        if (row == notFound)
            continue;
        float height = columnRect(i).height();
        float top = row * timeRowHeight;
        float highest = std::max<float>(0, column.values.size() * timeRowHeight - height);
        if (centered)
            column.offset = std::clamp<float>(std::round((top - (height - timeRowHeight) / 2) / timeRowHeight) * timeRowHeight, 0, highest);
        else if (top < column.offset)
            column.offset = top;
        else if (top + timeRowHeight > column.offset + height)
            column.offset = top + timeRowHeight - height;
    }
}

// Input

auto WebDateTimePickerWin::hitTest(FloatPoint point) -> Hit
{
    for (int i = 0; i < visibleSuggestions(); ++i) {
        if (suggestionRect(i).contains(point))
            return { Target::Suggestion, i };
    }
    if (clearRect().contains(point))
        return { Target::Clear };
    if (todayRect().contains(point))
        return { Target::Today };
    for (size_t column = 0; column < m_columns.size(); ++column) {
        auto rect = columnRect(column);
        if (!rect.contains(point))
            continue;
        int row = (point.y() - rect.y() + m_columns[column].offset) / timeRowHeight;
        if (row >= 0 && row < static_cast<int>(m_columns[column].values.size()))
            return { Target::TimeRow, row, static_cast<int>(column) };
        return { };
    }
    if (!hasCalendar())
        return { };
    if (titleRect().contains(point))
        return { Target::Title };
    for (bool next : { false, true }) {
        auto center = arrowCenter(next);
        if (std::abs(point.x() - center.x()) <= 16 && std::abs(point.y() - center.y()) <= 15)
            return { next ? Target::Next : Target::Previous };
    }
    for (int i = 0; i < (m_view == CalendarView::Days ? 42 : 12); ++i) {
        if (cellRect(i).contains(point))
            return { Target::Cell, i };
    }
    return { };
}

void WebDateTimePickerWin::mouseMoved(FloatPoint point)
{
    if (auto hit = hitTest(point); !(hit == m_hovered)) {
        m_hovered = hit;
        repaint();
    }
}

void WebDateTimePickerWin::mouseLeft()
{
    m_hovered = { };
    repaint();
}

void WebDateTimePickerWin::mouseUp(FloatPoint point)
{
    activate(hitTest(point));
    if (isShown()) {
        m_hovered = hitTest(point);
        repaint();
    }
}

void WebDateTimePickerWin::wheel(FloatPoint point, float notches)
{
    for (size_t i = 0; i < m_columns.size(); ++i) {
        auto rect = columnRect(i);
        if (!rect.contains(point))
            continue;
        auto& column = m_columns[i];
        float highest = std::max<float>(0, column.values.size() * timeRowHeight - rect.height());
        column.offset = std::clamp<float>(column.offset - notches * 3 * timeRowHeight, 0, highest);
        m_hovered = hitTest(point);
        repaint();
        return;
    }
    if (hasCalendar() && notches)
        page(notches > 0 ? -1 : 1);
}

void WebDateTimePickerWin::moveShown(int months)
{
    int64_t total = static_cast<int64_t>(m_shown.year) * 12 + m_shown.month + months;
    total = std::clamp<int64_t>(total, 12, 9999 * 12 + 11);
    m_shown = { static_cast<int>(total / 12), static_cast<int>(total % 12), 1 };
    repaint();
}

void WebDateTimePickerWin::page(int direction)
{
    switch (m_view) {
    case CalendarView::Days:
        moveShown(direction);
        break;
    case CalendarView::Months:
        moveShown(direction * 12);
        break;
    case CalendarView::Years:
        moveShown(direction * 144);
        break;
    }
}

void WebDateTimePickerWin::activate(const Hit& hit)
{
    switch (hit.target) {
    case Target::None:
        return;
    case Target::Previous:
        page(-1);
        return;
    case Target::Next:
        page(1);
        return;
    case Target::Title:
        m_view = m_view == CalendarView::Days ? CalendarView::Months : CalendarView::Years;
        repaint();
        return;
    case Target::Cell: {
        auto day = cellDay(hit.index);
        if (m_view == CalendarView::Years) {
            if (!isYearAllowed(day.year))
                return;
            m_shown.year = day.year;
            m_view = CalendarView::Months;
            repaint();
        } else if (m_view == CalendarView::Months) {
            if (m_type == Type::Month)
                chooseMonth(day.year, day.month);
            else {
                m_shown = day;
                m_view = CalendarView::Days;
                repaint();
            }
        } else
            chooseDay(day, m_type == Type::Date);
        return;
    }
    case Target::TimeRow: {
        auto& column = m_columns[hit.column];
        if (!isTimeAllowed(column.unit, column.values[hit.index]))
            return;
        setTimeValue(column.unit, column.values[hit.index]);
        if (m_type == Type::DateTimeLocal && !m_value)
            m_value = m_cursor;
        sendValue();
        return;
    }
    case Target::Clear:
        send(emptyString());
        endPicker();
        return;
    case Target::Today:
        if (m_type == Type::Month)
            chooseMonth(m_today.year, m_today.month);
        else
            chooseDay(m_today, m_type == Type::Date);
        return;
    case Target::Suggestion:
        send(m_parameters.suggestionValues[hit.index]);
        endPicker();
        return;
    }
}

void WebDateTimePickerWin::chooseDay(const Day& day, bool closes)
{
    if (!isAllowed(day))
        return;
    m_value = day;
    m_cursor = day;
    m_shown = day;
    m_view = CalendarView::Days;
    sendValue();
    if (closes)
        endPicker();
}

void WebDateTimePickerWin::chooseMonth(int year, int month)
{
    if (!isMonthAllowed(year, month))
        return;
    m_value = Day { year, month, 1 };
    sendValue();
    endPicker();
}

void WebDateTimePickerWin::send(const String& value)
{
    if (RefPtr page = m_page.get())
        page->didChooseDate(value);
}

void WebDateTimePickerWin::sendValue()
{
    auto date = [&] {
        return makeString(pad('0', 4, m_value->year), '-', pad('0', 2, m_value->month + 1), '-', pad('0', 2, m_value->day));
    };
    auto time = [&] {
        auto minutes = makeString(pad('0', 2, m_hour), ':', pad('0', 2, m_minute));
        if (!m_parameters.hasSecondField)
            return minutes;
        auto seconds = makeString(minutes, ':', pad('0', 2, m_second));
        return m_parameters.hasMillisecondField ? makeString(seconds, '.', pad('0', 3, m_millisecond)) : seconds;
    };

    switch (m_type) {
    case Type::Date:
        send(date());
        break;
    case Type::Month:
        send(makeString(pad('0', 4, m_value->year), '-', pad('0', 2, m_value->month + 1)));
        break;
    case Type::Time:
        send(time());
        break;
    case Type::DateTimeLocal:
        send(makeString(date(), 'T', time()));
        break;
    }
    repaint();
}

bool WebDateTimePickerWin::keyDown(unsigned key)
{
    if (key == VK_ESCAPE) {
        endPicker();
        return true;
    }
    // With the mouse the keys stay with the field, where they change the day, the month or the year.
    if (!m_keyboard)
        return false;

    int parts = m_columns.size();
    if (key == VK_TAB) {
        int next = m_keyboardPart + (::GetKeyState(VK_SHIFT) < 0 ? -1 : 1);
        if (next < (hasCalendar() ? 0 : 1) || next > parts) {
            endPicker();
            return false;
        }
        m_keyboardPart = next;
        repaint();
        return true;
    }

    if (m_keyboardPart) {
        auto& column = m_columns[m_keyboardPart - 1];
        int count = column.values.size();
        int row = std::max<int>(0, static_cast<int>(column.values.find(timeValue(column.unit))));
        switch (key) {
        case VK_UP:
            row = (row + count - 1) % count;
            break;
        case VK_DOWN:
            row = (row + 1) % count;
            break;
        case VK_LEFT:
            m_keyboardPart = std::max(1, m_keyboardPart - 1);
            repaint();
            return true;
        case VK_RIGHT:
            m_keyboardPart = std::min(parts, m_keyboardPart + 1);
            repaint();
            return true;
        case VK_RETURN:
        case VK_SPACE:
            endPicker();
            return true;
        default:
            return false;
        }
        activate({ Target::TimeRow, row, m_keyboardPart - 1 });
        revealTime(false);
        return true;
    }

    bool monthsOnly = m_type == Type::Month;
    int days = 0;
    int months = 0;
    switch (key) {
    case VK_LEFT:
        (monthsOnly ? months : days) = -1;
        break;
    case VK_RIGHT:
        (monthsOnly ? months : days) = 1;
        break;
    case VK_UP:
        monthsOnly ? months = -3 : days = -7;
        break;
    case VK_DOWN:
        monthsOnly ? months = 3 : days = 7;
        break;
    case VK_PRIOR:
        months = monthsOnly ? -12 : -1;
        break;
    case VK_NEXT:
        months = monthsOnly ? 12 : 1;
        break;
    case VK_HOME:
        days = monthsOnly ? 0 : 1 - m_cursor.day;
        break;
    case VK_END:
        days = monthsOnly ? 0 : daysInMonth(m_cursor.year, m_cursor.month) - m_cursor.day;
        break;
    case VK_RETURN:
    case VK_SPACE:
        if (monthsOnly)
            chooseMonth(m_cursor.year, m_cursor.month);
        else
            chooseDay(m_cursor, true);
        return true;
    default:
        return false;
    }

    Day moved = m_cursor;
    if (months) {
        int total = std::clamp(moved.year * 12 + moved.month + months, 12, 9999 * 12 + 11);
        moved = { total / 12, total % 12, moved.day };
        moved.day = std::min(moved.day, daysInMonth(moved.year, moved.month));
    }
    if (days)
        moved = dayFromDaysSinceEpoch(daysSinceEpoch(moved) + days);
    if (moved.year >= 1 && moved.year <= 9999)
        m_cursor = moved;
    m_shown = m_cursor;
    m_view = monthsOnly ? CalendarView::Months : CalendarView::Days;
    repaint();
    return true;
}

// Painting

String WebDateTimePickerWin::titleText() const
{
    switch (m_view) {
    case CalendarView::Years: {
        int first = m_shown.year - m_shown.year % 12;
        return makeString(std::max(first, 1), u'–', first + 11);
    }
    case CalendarView::Months:
        return String::number(m_shown.year);
    case CalendarView::Days:
        break;
    }

    // "January 2027", in the order of the language. Windows knows the years from 1601.
    SYSTEMTIME date { };
    date.wYear = m_shown.year;
    date.wMonth = m_shown.month + 1;
    date.wDay = 1;
    std::array<wchar_t, 128> buffer { };
    auto locale = m_locale.wideCharacters();
    int length = ::GetDateFormatEx(locale.span().data(), DATE_YEARMONTH, &date, nullptr, buffer.data(), buffer.size(), nullptr);
    if (length > 1) {
        auto title = String(buffer.data(), length - 1);
        return makeString(title.left(1).convertToUppercaseWithoutLocale(), title.substring(1));
    }
    return makeString(localeString(LOCALE_SMONTHNAME1 + m_shown.month), ' ', m_shown.year);
}

void WebDateTimePickerWin::paintCalendar(Painter& painter)
{
    auto& colors = palette();

    auto title = titleText();
    auto titleBox = titleRect();
    titleBox.setWidth(std::min(titleBox.width(), textWidth(title, FontStyle::Bold) + (m_view == CalendarView::Years ? 18 : 34)));
    if (m_hovered.target == Target::Title && m_view != CalendarView::Years)
        painter.fill(titleBox, colors.hover, 5);
    painter.text(title, { titleBox.x() + 9, titleBox.y(), titleBox.width() - 9, titleBox.height() }, colors.text, TextAlign::Left, FontStyle::Bold);
    if (m_view != CalendarView::Years)
        painter.chevron({ titleBox.maxX() - 13, titleBox.y() + titleBox.height() / 2 + 1 }, 8, 90, colors.secondaryText);

    for (bool next : { false, true }) {
        auto center = arrowCenter(next);
        if (m_hovered.target == (next ? Target::Next : Target::Previous))
            painter.fill({ center.x() - 15, center.y() - 15, 30, 30 }, colors.hover, 5);
        painter.chevron(center, 10, next ? 0 : 180, colors.text);
    }

    if (m_view != CalendarView::Days) {
        for (int i = 0; i < 12; ++i) {
            auto day = cellDay(i);
            auto rect = cellRect(i);
            rect.inflate(-3);
            bool years = m_view == CalendarView::Years;
            bool selected = m_value && m_value->year == day.year && (years || m_value->month == day.month);
            bool allowed = years ? isYearAllowed(day.year) : isMonthAllowed(day.year, day.month);
            if (selected)
                painter.fill(rect, colors.accent, 6);
            else if (allowed && m_hovered == Hit { Target::Cell, i })
                painter.fill(rect, colors.hover, 6);
            if (m_keyboard && !m_keyboardPart && !years && m_cursor.year == day.year && m_cursor.month == day.month)
                painter.stroke(rect, selected ? colors.text : colors.accent, 6, 1.5);
            bool current = m_today.year == day.year && (years || m_today.month == day.month);
            auto text = years ? String::number(day.year) : localeString(LOCALE_SABBREVMONTHNAME1 + i);
            painter.text(text, rect, selected ? colors.accentText : !allowed ? colors.disabledText : current ? colors.accent : colors.text, TextAlign::Center, current ? FontStyle::Bold : FontStyle::Regular);
        }
        return;
    }

    for (int i = 0; i < 7; ++i) {
        // Short names first: in some languages only these fit.
        auto name = localeString(LOCALE_SSHORTESTDAYNAME1 + (m_firstWeekday + i) % 7);
        painter.text(name, { padding + i * cellWidth, padding + headerHeight, cellWidth, weekdayHeight }, colors.secondaryText, TextAlign::Center, FontStyle::Small);
    }

    for (int i = 0; i < 42; ++i) {
        auto day = cellDay(i);
        auto cell = cellRect(i);
        FloatRect rect { cell.x() + (cellWidth - 30) / 2, cell.y() + 1, 30, 30 };
        bool selected = m_value == day;
        bool allowed = isAllowed(day);
        bool outside = day.month != m_shown.month;
        bool today = day == m_today;
        if (selected)
            painter.fill(rect, colors.accent, 15);
        else if (allowed && m_hovered == Hit { Target::Cell, i })
            painter.fill(rect, colors.hover, 15);
        if (m_keyboard && !m_keyboardPart && m_cursor == day)
            painter.stroke(rect, selected ? colors.text : colors.accent, 15, 1.5);
        auto color = selected ? colors.accentText : !allowed ? colors.disabledText : today ? colors.accent : outside ? colors.secondaryText : colors.text;
        painter.text(String::number(day.day), rect, color, TextAlign::Center, today || selected ? FontStyle::Bold : FontStyle::Regular);
    }
}

void WebDateTimePickerWin::paintTime(Painter& painter)
{
    auto& colors = palette();
    for (size_t i = 0; i < m_columns.size(); ++i) {
        auto& column = m_columns[i];
        auto area = columnRect(i);
        int selectedValue = timeValue(column.unit);
        for (size_t row = 0; row < column.values.size(); ++row) {
            auto rect = timeRowRect(i, row);
            if (rect.maxY() <= area.y() || rect.y() >= area.maxY())
                continue;
            rect.inflate(-1);
            int value = column.values[row];
            bool selected = value == selectedValue;
            bool allowed = isTimeAllowed(column.unit, value);
            bool filled = selected && m_hasTimeValue;
            if (filled)
                painter.fill(rect, colors.accent, 5);
            else if (allowed && m_hovered == Hit { Target::TimeRow, static_cast<int>(row), static_cast<int>(i) })
                painter.fill(rect, colors.hover, 5);
            if (selected && (!m_hasTimeValue || (m_keyboard && m_keyboardPart == static_cast<int>(i) + 1)))
                painter.stroke(rect, filled ? colors.text : colors.accent, 5, 1.5);
            painter.text(column.labels[row], rect, filled ? colors.accentText : allowed ? colors.text : colors.disabledText, TextAlign::Center, filled ? FontStyle::Bold : FontStyle::Regular);
        }
    }

    // Rows that are cut at the edges.
    auto first = columnRect(0);
    float width = m_columns.size() * columnWidth;
    painter.fill({ first.x(), 0, width, first.y() }, colors.background);
    painter.fill({ first.x(), first.maxY(), width, timeRowHeight }, colors.background);
    if (hasCalendar())
        painter.fill({ first.x() - padding / 2, padding, 1, first.height() }, colors.line);
}

void WebDateTimePickerWin::paint(Painter& painter)
{
    auto& colors = palette();
    if (hasTime())
        paintTime(painter);
    if (hasCalendar())
        paintCalendar(painter);

    auto button = [&](const FloatRect& rect, const String& text, Target target) {
        if (rect.isEmpty())
            return;
        if (m_hovered.target == target)
            painter.fill(rect, colors.hover, 5);
        painter.text(text, rect, colors.accent, TextAlign::Center);
    };
    button(clearRect(), m_clearText, Target::Clear);
    button(todayRect(), m_todayText, Target::Today);

    for (int i = 0; i < visibleSuggestions(); ++i) {
        auto rect = suggestionRect(i);
        if (!i)
            painter.fill({ rect.x(), rect.y() - 2, rect.width(), 1 }, colors.line);
        if (m_hovered == Hit { Target::Suggestion, i })
            painter.fill(rect, colors.hover, 5);
        FloatRect content { rect.x() + 9, rect.y(), rect.width() - 18, rect.height() };
        painter.text(m_parameters.localizedSuggestionValues[i], content, colors.text);
        painter.text(m_parameters.suggestionLabels[i], content, colors.secondaryText, TextAlign::Right, FontStyle::Small);
    }
}

} // namespace WebKit
