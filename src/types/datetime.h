#pragma once

#include "common/status.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace mapsql
{

// DATE, TIME and TIMESTAMP as stored: days since 1970-01-01, microseconds since midnight, and
// microseconds since 1970-01-01 00:00:00. Dates use the proleptic Gregorian calendar.

struct CivilDate
{
    std::int32_t year;
    std::uint32_t month; // 1 to 12
    std::uint32_t day;   // 1 to 31

    bool operator==(const CivilDate &) const = default;
};

inline constexpr std::int64_t kMicrosPerSecond = 1'000'000;
inline constexpr std::int64_t kMicrosPerDay = 86'400 * kMicrosPerSecond;
// The range of DATE: 0001-01-01 and 9999-12-31.
inline constexpr std::int32_t kMinDate = -719'162;
inline constexpr std::int32_t kMaxDate = 2'932'896;

// Days since 1970-01-01 of a valid date (no range check).
std::int32_t DaysFromCivil(CivilDate date) noexcept;
CivilDate CivilFromDays(std::int32_t days) noexcept;

// "2026-12-24"
std::string FormatDate(std::int32_t days);
// "13:45:00", or "13:45:00.25" when there are fractional seconds.
std::string FormatTime(std::int64_t micros);
// "2026-12-24 13:45:00"
std::string FormatTimestamp(std::int64_t micros);

// The text forms CAST reads (ISO 8601), each optionally surrounded by whitespace:
// - a date is YYYY-MM-DD, from 0001-01-01 to 9999-12-31: '2026-12-24';
// - a time is HH:MM:SS with up to 6 digits after the point: '13:45:00', '13:45:00.25';
// - a timestamp is a date, a space or a T, and a time: '2026-12-24 13:45:00'.
// Anything else is kDataError, saying what is wrong: "`'2026-02-30'` isn't a date: 2026-02 has
// 28 days".
Result<std::int32_t> ParseDate(std::string_view text);
Result<std::int64_t> ParseTime(std::string_view text);
Result<std::int64_t> ParseTimestamp(std::string_view text);

} // namespace mapsql
