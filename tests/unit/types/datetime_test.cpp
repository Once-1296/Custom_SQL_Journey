#include "types/datetime.h"

#include <gtest/gtest.h>

namespace mapsql
{
namespace
{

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

} // namespace
} // namespace mapsql
