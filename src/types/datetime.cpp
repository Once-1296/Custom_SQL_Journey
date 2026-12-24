#include "types/datetime.h"

#include <cstdio>

namespace mapsql
{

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

} // namespace mapsql
