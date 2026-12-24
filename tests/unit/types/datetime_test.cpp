#include "types/datetime.h"

#include <gtest/gtest.h>

#include <string>
#include <string_view>

namespace mapsql
{
namespace
{

// What parsing gives, formatted back as text, or "error: message".
std::string Date(std::string_view text)
{
    const Result<std::int32_t> days = ParseDate(text);
    return days.IsOk() ? FormatDate(*days) : "error: " + days.GetStatus().Message();
}

std::string Time(std::string_view text)
{
    const Result<std::int64_t> micros = ParseTime(text);
    return micros.IsOk() ? FormatTime(*micros) : "error: " + micros.GetStatus().Message();
}

std::string Timestamp(std::string_view text)
{
    const Result<std::int64_t> micros = ParseTimestamp(text);
    return micros.IsOk() ? FormatTimestamp(*micros) : "error: " + micros.GetStatus().Message();
}

TEST(DateTimeTest, KnownDates)
{
    EXPECT_EQ(DaysFromCivil({1970, 1, 1}), 0);
    EXPECT_EQ(DaysFromCivil({2000, 1, 1}), 10957);
    EXPECT_EQ(DaysFromCivil({2000, 2, 29}), 11016);
    EXPECT_EQ(DaysFromCivil({1969, 12, 31}), -1);
    EXPECT_EQ(DaysFromCivil({1, 1, 1}), kMinDate);
    EXPECT_EQ(DaysFromCivil({9999, 12, 31}), kMaxDate);
    EXPECT_EQ(CivilFromDays(kMinDate), (CivilDate{1, 1, 1}));
    EXPECT_EQ(CivilFromDays(11016), (CivilDate{2000, 2, 29}));
}

TEST(DateTimeTest, EveryDateInRangeRoundTrips)
{
    CivilDate previous = CivilFromDays(kMinDate - 1);
    for (std::int32_t days = kMinDate; days <= kMaxDate; ++days)
    {
        const CivilDate date = CivilFromDays(days);
        ASSERT_EQ(DaysFromCivil(date), days);
        // Each day follows the one before.
        const bool next_day = date.year == previous.year && date.month == previous.month &&
                              date.day == previous.day + 1;
        const bool next_month =
            date.day == 1 &&
            ((date.year == previous.year && date.month == previous.month + 1) ||
             (date.year == previous.year + 1 && date.month == 1 && previous.month == 12));
        ASSERT_TRUE(next_day || next_month) << FormatDate(days);
        previous = date;
    }
}

TEST(DateTimeTest, Formatting)
{
    EXPECT_EQ(FormatDate(DaysFromCivil({2026, 12, 24})), "2026-12-24");
    EXPECT_EQ(FormatDate(kMinDate), "0001-01-01");
    EXPECT_EQ(FormatTime(0), "00:00:00");
    EXPECT_EQ(FormatTime(kMicrosPerDay - 1), "23:59:59.999999");
    EXPECT_EQ(FormatTime(45 * kMicrosPerSecond + 120'000), "00:00:45.12");
    EXPECT_EQ(FormatTimestamp(0), "1970-01-01 00:00:00");
    EXPECT_EQ(FormatTimestamp(-kMicrosPerDay), "1969-12-31 00:00:00");
}

TEST(ParseDateTest, ReadsIsoDates)
{
    EXPECT_EQ(Date("2026-12-24"), "2026-12-24");
    EXPECT_EQ(Date(" 2026-12-24\t"), "2026-12-24");
    EXPECT_EQ(Date("0001-01-01"), "0001-01-01");
    EXPECT_EQ(Date("9999-12-31"), "9999-12-31");
    EXPECT_EQ(*ParseDate("1970-01-01"), 0);
    EXPECT_EQ(*ParseDate("1969-12-31"), -1);
}

TEST(ParseDateTest, KnowsWhichYearsAreLeapYears)
{
    EXPECT_EQ(Date("2024-02-29"), "2024-02-29");
    EXPECT_EQ(Date("2000-02-29"), "2000-02-29");
    EXPECT_EQ(Date("1900-02-29"), "error: `'1900-02-29'` isn't a date: 1900-02 has 28 days");
    EXPECT_EQ(Date("2026-02-29"), "error: `'2026-02-29'` isn't a date: 2026-02 has 28 days");
}

TEST(ParseDateTest, EachPartMustBeInRange)
{
    EXPECT_EQ(Date("0000-01-01"), "error: `'0000-01-01'` isn't a date: years go from 0001 to 9999");
    EXPECT_EQ(Date("2026-13-01"), "error: `'2026-13-01'` isn't a date: months go from 01 to 12");
    EXPECT_EQ(Date("2026-00-10"), "error: `'2026-00-10'` isn't a date: months go from 01 to 12");
    EXPECT_EQ(Date("2026-04-31"), "error: `'2026-04-31'` isn't a date: 2026-04 has 30 days");
    EXPECT_EQ(Date("2026-01-00"), "error: `'2026-01-00'` isn't a date: 2026-01 has 31 days");
}

TEST(ParseDateTest, OnlyTheIsoShapeIsADate)
{
    for (const char *text : {"2026/12/24", "26-12-24", "2026-1-5", "20261224", "2026-12-24x",
                             "2026-12-24 00:00:00", "", "today", "+2026-12-24"})
    {
        EXPECT_EQ(Date(text), "error: `'" + std::string(text) +
                                  "'` isn't a date; write dates as YYYY-MM-DD, such as "
                                  "`'2026-12-24'`")
            << text;
    }
}

TEST(ParseTimeTest, ReadsTimesToTheMicrosecond)
{
    EXPECT_EQ(Time("13:45:00"), "13:45:00");
    EXPECT_EQ(Time("13:45:00.25"), "13:45:00.25");
    EXPECT_EQ(Time("00:00:00.000001"), "00:00:00.000001");
    EXPECT_EQ(Time(" 23:59:59.999999 "), "23:59:59.999999");
    EXPECT_EQ(*ParseTime("00:00:01.5"), 1'500'000);
}

TEST(ParseTimeTest, EachPartMustBeInRange)
{
    EXPECT_EQ(Time("24:00:00"), "error: `'24:00:00'` isn't a time: hours go from 00 to 23");
    EXPECT_EQ(Time("12:60:00"), "error: `'12:60:00'` isn't a time: minutes go from 00 to 59");
    EXPECT_EQ(Time("12:00:60"), "error: `'12:00:60'` isn't a time: seconds go from 00 to 59");
    EXPECT_EQ(Time("12:00:00.1234567"), "error: `'12:00:00.1234567'` isn't a time: times have "
                                        "at most 6 digits after the point (microseconds)");
}

TEST(ParseTimeTest, OnlyTheIsoShapeIsATime)
{
    for (const char *text : {"12:00", "1:02:03", "12:00:00.", "12:00:00 pm", "12-00-00", "noon"})
    {
        EXPECT_EQ(Time(text), "error: `'" + std::string(text) +
                                  "'` isn't a time; write times as HH:MM:SS, such as "
                                  "`'13:45:00'`")
            << text;
    }
}

TEST(ParseTimestampTest, ReadsADateAndATime)
{
    EXPECT_EQ(Timestamp("2026-12-24 13:45:00"), "2026-12-24 13:45:00");
    EXPECT_EQ(Timestamp("2026-12-24T13:45:00.5"), "2026-12-24 13:45:00.5");
    EXPECT_EQ(Timestamp("0001-01-01 00:00:00"), "0001-01-01 00:00:00");
    EXPECT_EQ(Timestamp("9999-12-31 23:59:59.999999"), "9999-12-31 23:59:59.999999");
    EXPECT_EQ(*ParseTimestamp("1969-12-31 23:59:59.5"), -500'000);
}

TEST(ParseTimestampTest, ReportsTheFirstPartThatIsWrong)
{
    EXPECT_EQ(Timestamp("2026-02-30 10:00:00"),
              "error: `'2026-02-30 10:00:00'` isn't a timestamp: 2026-02 has 28 days");
    EXPECT_EQ(Timestamp("2026-12-24 25:00:00"),
              "error: `'2026-12-24 25:00:00'` isn't a timestamp: hours go from 00 to 23");
}

TEST(ParseTimestampTest, NeedsBothADateAndATime)
{
    for (const char *text : {"2026-12-24", "2026-12-24 ", "2026-12-24  13:45:00",
                             "2026-12-24t13:45:00", "13:45:00", "2026-12-24 13:45"})
    {
        EXPECT_EQ(Timestamp(text), "error: `'" + std::string(text) +
                                       "'` isn't a timestamp; write timestamps as YYYY-MM-DD "
                                       "HH:MM:SS, such as `'2026-12-24 13:45:00'`")
            << text;
    }
}

TEST(ParseDateTest, EveryFormattedDateReadsBack)
{
    for (std::int32_t days = kMinDate; days <= kMaxDate; days += 97)
    {
        ASSERT_EQ(ParseDate(FormatDate(days)).ValueOr(0), days) << FormatDate(days);
    }
}

TEST(ParseTimestampTest, EveryFormattedTimestampReadsBack)
{
    const std::int64_t first = std::int64_t{kMinDate} * kMicrosPerDay;
    const std::int64_t last = (std::int64_t{kMaxDate} + 1) * kMicrosPerDay - 1;
    // A stride that isn't a multiple of a second, so fractions of every length come up.
    const std::int64_t stride = (last - first) / 50'000 + 123'457;
    for (std::int64_t micros = first; micros <= last; micros += stride)
    {
        ASSERT_EQ(ParseTimestamp(FormatTimestamp(micros)).ValueOr(0), micros)
            << FormatTimestamp(micros);
    }
}

} // namespace
} // namespace mapsql
