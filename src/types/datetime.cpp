#include "types/datetime.h"

#include "common/sql_text.h"

#include <cstdio>

namespace mapsql
{
namespace
{

bool IsLeapYear(std::int32_t year) noexcept
{
    return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
}

std::uint32_t DaysInMonth(std::int32_t year, std::uint32_t month) noexcept
{
    static constexpr std::uint32_t kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return month == 2 && IsLeapYear(year) ? 29 : kDays[month - 1];
}

bool IsSpace(char c) noexcept
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

std::string_view Trim(std::string_view text) noexcept
{
    while (!text.empty() && IsSpace(text.front()))
    {
        text.remove_prefix(1);
    }
    while (!text.empty() && IsSpace(text.back()))
    {
        text.remove_suffix(1);
    }
    return text;
}

// Reads exactly `count` digits at text[pos], advancing past them; -1 if they aren't all there.
std::int64_t ReadDigits(std::string_view text, std::size_t &pos, int count) noexcept
{
    std::int64_t value = 0;
    for (int i = 0; i < count; ++i, ++pos)
    {
        if (pos >= text.size() || text[pos] < '0' || text[pos] > '9')
        {
            return -1;
        }
        value = value * 10 + (text[pos] - '0');
    }
    return value;
}

bool Expect(std::string_view text, std::size_t &pos, char c) noexcept
{
    if (pos < text.size() && text[pos] == c)
    {
        ++pos;
        return true;
    }
    return false;
}

// What a date or time read found: its value, or a problem. An empty problem means the text doesn't
// have the shape at all; otherwise it says which part is out of range.
struct Reading
{
    std::int64_t value = 0;
    std::string problem;
    bool ok = false;
};

Reading Fail(std::string problem = "")
{
    return Reading{0, std::move(problem), false};
}

Reading ReadDate(std::string_view text, std::size_t &pos)
{
    const std::int64_t year = ReadDigits(text, pos, 4);
    if (year < 0 || !Expect(text, pos, '-'))
    {
        return Fail();
    }
    const std::int64_t month = ReadDigits(text, pos, 2);
    if (month < 0 || !Expect(text, pos, '-'))
    {
        return Fail();
    }
    const std::int64_t day = ReadDigits(text, pos, 2);
    if (day < 0)
    {
        return Fail();
    }
    if (year == 0)
    {
        return Fail("years go from 0001 to 9999");
    }
    if (month < 1 || month > 12)
    {
        return Fail("months go from 01 to 12");
    }
    const auto civil_year = static_cast<std::int32_t>(year);
    const auto civil_month = static_cast<std::uint32_t>(month);
    const std::uint32_t days = DaysInMonth(civil_year, civil_month);
    if (day < 1 || day > days)
    {
        char month_text[16];
        std::snprintf(month_text, sizeof(month_text), "%04d-%02u", civil_year, civil_month);
        return Fail(std::string(month_text) + " has " + std::to_string(days) + " days");
    }
    return Reading{DaysFromCivil({civil_year, civil_month, static_cast<std::uint32_t>(day)}), "",
                   true};
}

Reading ReadTime(std::string_view text, std::size_t &pos)
{
    const std::int64_t hour = ReadDigits(text, pos, 2);
    if (hour < 0 || !Expect(text, pos, ':'))
    {
        return Fail();
    }
    const std::int64_t minute = ReadDigits(text, pos, 2);
    if (minute < 0 || !Expect(text, pos, ':'))
    {
        return Fail();
    }
    const std::int64_t second = ReadDigits(text, pos, 2);
    if (second < 0)
    {
        return Fail();
    }
    std::int64_t micros = 0;
    if (Expect(text, pos, '.'))
    {
        int digits = 0;
        for (; pos < text.size() && text[pos] >= '0' && text[pos] <= '9'; ++pos, ++digits)
        {
            if (digits < 6)
            {
                micros = micros * 10 + (text[pos] - '0');
            }
        }
        if (digits == 0)
        {
            return Fail();
        }
        if (digits > 6)
        {
            return Fail("times have at most 6 digits after the point (microseconds)");
        }
        for (; digits < 6; ++digits)
        {
            micros *= 10;
        }
    }
    if (hour > 23)
    {
        return Fail("hours go from 00 to 23");
    }
    if (minute > 59)
    {
        return Fail("minutes go from 00 to 59");
    }
    if (second > 59)
    {
        return Fail("seconds go from 00 to 59");
    }
    return Reading{((hour * 60 + minute) * 60 + second) * kMicrosPerSecond + micros, "", true};
}

// The kDataError for text that isn't a `what`, written like `example`.
Status NotA(std::string_view text, const Reading &reading, std::string_view what,
            std::string_view shape, std::string_view example)
{
    std::string message = TextForMessage(text) + " isn't a " + std::string(what);
    if (reading.problem.empty())
    {
        message += "; write " + std::string(what) + "s as " + std::string(shape) + ", such as `'" +
                   std::string(example) + "'`";
    }
    else
    {
        message += ": " + reading.problem;
    }
    return Status(ErrorCode::kDataError, message);
}

} // namespace

// The algorithms are Howard Hinnant's "days_from_civil" and "civil_from_days":
// https://howardhinnant.github.io/date_algorithms.html

std::int32_t DaysFromCivil(CivilDate date) noexcept
{
    const std::int64_t year = date.year - (date.month <= 2 ? 1 : 0);
    const std::int64_t era = (year >= 0 ? year : year - 399) / 400;
    const auto year_of_era = static_cast<std::uint32_t>(year - era * 400);
    const std::uint32_t month = date.month > 2 ? date.month - 3 : date.month + 9;
    const std::uint32_t day_of_year = (153 * month + 2) / 5 + date.day - 1;
    const std::uint32_t day_of_era =
        year_of_era * 365 + year_of_era / 4 - year_of_era / 100 + day_of_year;
    return static_cast<std::int32_t>(era * 146097 + std::int64_t{day_of_era} - 719468);
}

CivilDate CivilFromDays(std::int32_t days) noexcept
{
    const std::int64_t z = std::int64_t{days} + 719468;
    const std::int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const auto day_of_era = static_cast<std::uint32_t>(z - era * 146097);
    const std::uint32_t year_of_era =
        (day_of_era - day_of_era / 1460 + day_of_era / 36524 - day_of_era / 146096) / 365;
    const std::uint32_t day_of_year =
        day_of_era - (365 * year_of_era + year_of_era / 4 - year_of_era / 100);
    const std::uint32_t shifted_month = (5 * day_of_year + 2) / 153;
    const std::uint32_t day = day_of_year - (153 * shifted_month + 2) / 5 + 1;
    const std::uint32_t month = shifted_month < 10 ? shifted_month + 3 : shifted_month - 9;
    const std::int64_t year = std::int64_t{year_of_era} + era * 400 + (month <= 2 ? 1 : 0);
    return {static_cast<std::int32_t>(year), month, day};
}

std::string FormatDate(std::int32_t days)
{
    const CivilDate date = CivilFromDays(days);
    char text[32];
    std::snprintf(text, sizeof(text), "%04d-%02u-%02u", date.year, date.month, date.day);
    return text;
}

std::string FormatTime(std::int64_t micros)
{
    const std::int64_t seconds = micros / kMicrosPerSecond;
    const std::int64_t fraction = micros % kMicrosPerSecond;
    char text[32];
    std::snprintf(text, sizeof(text), "%02lld:%02lld:%02lld",
                  static_cast<long long>(seconds / 3600), static_cast<long long>(seconds / 60 % 60),
                  static_cast<long long>(seconds % 60));
    std::string out = text;
    if (fraction != 0)
    {
        std::snprintf(text, sizeof(text), ".%06lld", static_cast<long long>(fraction));
        std::string digits = text;
        while (digits.back() == '0')
        {
            digits.pop_back();
        }
        out += digits;
    }
    return out;
}

std::string FormatTimestamp(std::int64_t micros)
{
    std::int64_t days = micros / kMicrosPerDay;
    std::int64_t time = micros % kMicrosPerDay;
    if (time < 0)
    {
        --days;
        time += kMicrosPerDay;
    }
    return FormatDate(static_cast<std::int32_t>(days)) + " " + FormatTime(time);
}

Result<std::int32_t> ParseDate(std::string_view text)
{
    const std::string_view trimmed = Trim(text);
    std::size_t pos = 0;
    Reading date = ReadDate(trimmed, pos);
    if (date.ok && pos != trimmed.size())
    {
        date = Fail();
    }
    if (!date.ok)
    {
        return NotA(text, date, "date", "YYYY-MM-DD", "2026-12-24");
    }
    return static_cast<std::int32_t>(date.value);
}

Result<std::int64_t> ParseTime(std::string_view text)
{
    const std::string_view trimmed = Trim(text);
    std::size_t pos = 0;
    Reading time = ReadTime(trimmed, pos);
    if (time.ok && pos != trimmed.size())
    {
        time = Fail();
    }
    if (!time.ok)
    {
        return NotA(text, time, "time", "HH:MM:SS", "13:45:00");
    }
    return time.value;
}

Result<std::int64_t> ParseTimestamp(std::string_view text)
{
    const std::string_view trimmed = Trim(text);
    std::size_t pos = 0;
    Reading date = ReadDate(trimmed, pos);
    Reading time;
    if (date.ok && (Expect(trimmed, pos, ' ') || Expect(trimmed, pos, 'T')))
    {
        time = ReadTime(trimmed, pos);
        if (time.ok && pos != trimmed.size())
        {
            time = Fail();
        }
    }
    const Reading &failed = !date.ok ? date : time;
    if (!date.ok || !time.ok)
    {
        return NotA(text, failed, "timestamp", "YYYY-MM-DD HH:MM:SS", "2026-12-24 13:45:00");
    }
    return date.value * kMicrosPerDay + time.value;
}

} // namespace mapsql
