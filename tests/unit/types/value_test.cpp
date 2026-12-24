#include "types/value.h"

#include <gtest/gtest.h>

#include <limits>
#include <sstream>

namespace mapsql
{
namespace
{

TEST(ValueTest, ToStringShowsEachType)
{
    EXPECT_EQ(Value::Null(LogicalType::Integer()).ToString(), "NULL");
    EXPECT_EQ(Value::Boolean(true).ToString(), "TRUE");
    EXPECT_EQ(Value::Boolean(false).ToString(), "FALSE");
    EXPECT_EQ(Value::SmallInt(-7).ToString(), "-7");
    EXPECT_EQ(Value::BigInt(std::numeric_limits<std::int64_t>::min()).ToString(),
              "-9223372036854775808");
    EXPECT_EQ(Value::Real(0.1f).ToString(), "0.1");
    EXPECT_EQ(Value::Double(0.1).ToString(), "0.1");
    EXPECT_EQ(Value::Double(1e300).ToString(), "1e+300");
    EXPECT_EQ(Value::Text("plain text").ToString(), "plain text");
    EXPECT_EQ(Value::Blob(std::string("\xCA\xFE\x01", 3)).ToString(), "X'CAFE01'");
    EXPECT_EQ(Value::Date(0).ToString(), "1970-01-01");
    EXPECT_EQ(Value::Time(13 * 3600 * 1'000'000LL + 250'000).ToString(), "13:00:00.25");
    EXPECT_EQ(Value::Timestamp(-1).ToString(), "1969-12-31 23:59:59.999999");
}

TEST(ValueTest, DecimalsShowExactlyTheirScale)
{
    const LogicalType money = LogicalType::Decimal(10, 2);
    EXPECT_EQ(Value::Decimal(1230, money).ToString(), "12.30");
    EXPECT_EQ(Value::Decimal(-5, money).ToString(), "-0.05");
    EXPECT_EQ(Value::Decimal(0, money).ToString(), "0.00");
    EXPECT_EQ(Value::Decimal(42, LogicalType::Decimal(5, 0)).ToString(), "42");
    EXPECT_EQ(Value::Decimal(std::numeric_limits<std::int64_t>::min(), LogicalType::Decimal(18, 18))
                  .ToString(),
              "-9.223372036854775808");
}

TEST(ValueTest, EqualityIsIdentity)
{
    EXPECT_EQ(Value::Null(LogicalType::Text()), Value::Null(LogicalType::Text()));
    EXPECT_NE(Value::Null(LogicalType::Text()), Value::Null(LogicalType::Blob()));
    EXPECT_NE(Value::Integer(1), Value::BigInt(1));
    EXPECT_NE(Value::Text("a"), Value::Blob("a"));
    EXPECT_NE(Value::Text("a"), Value::Text("a", LogicalType::Varchar(1)));
    EXPECT_EQ(Value::Text("a"), Value::Text("a"));
    EXPECT_NE(Value::Integer(1), Value::Null(LogicalType::Integer()));
}

TEST(ValueTest, AccessorsReturnThePayload)
{
    EXPECT_TRUE(Value::Boolean(true).GetBoolean());
    EXPECT_EQ(Value::Integer(-3).GetInteger(), -3);
    EXPECT_EQ(Value::Date(12).GetInteger(), 12);
    EXPECT_EQ(Value::Real(1.5f).GetDouble(), 1.5);
    EXPECT_EQ(Value::Blob("xy").GetBytes(), "xy");
    EXPECT_TRUE(Value().IsNull());
    EXPECT_FALSE(Value().Type().IsValid());
}

TEST(ValueTest, PrintsWithItsType)
{
    std::ostringstream out;
    out << Value::BigInt(42);
    EXPECT_EQ(out.str(), "BIGINT 42");
}

} // namespace
} // namespace mapsql
