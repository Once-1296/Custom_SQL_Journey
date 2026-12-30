#include "types/type.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace mapsql
{
namespace
{

Result<LogicalType> FromSql(std::string_view name, std::vector<std::string_view> arguments = {})
{
    return LogicalType::FromSql(name, arguments);
}

std::string ErrorOf(std::string_view name, std::vector<std::string_view> arguments = {})
{
    return FromSql(name, std::move(arguments)).GetStatus().Message();
}

TEST(LogicalTypeTest, NamesAndAliasesInAnyLetterCase)
{
    EXPECT_EQ(FromSql("BIGINT").Value(), LogicalType::BigInt());
    EXPECT_EQ(FromSql("bigint").Value(), LogicalType::BigInt());
    EXPECT_EQ(FromSql("Int").Value(), LogicalType::Integer());
    EXPECT_EQ(FromSql("BOOL").Value(), LogicalType::Boolean());
    EXPECT_EQ(FromSql("float").Value(), LogicalType::Double());
    EXPECT_EQ(FromSql("NUMERIC", {"6", "3"}).Value(), LogicalType::Decimal(6, 3));
    EXPECT_EQ(FromSql("timestamp").Value(), LogicalType::Timestamp());
}

TEST(LogicalTypeTest, DecimalDefaults)
{
    EXPECT_EQ(FromSql("DECIMAL").Value(), LogicalType::Decimal(18, 0));
    EXPECT_EQ(FromSql("DECIMAL", {"7"}).Value(), LogicalType::Decimal(7, 0));
}

TEST(LogicalTypeTest, WrongArgumentsAreTypeErrors)
{
    EXPECT_EQ(FromSql("INT", {"4"}).GetStatus().Code(), ErrorCode::kTypeError);
    EXPECT_EQ(ErrorOf("int", {"4"}), "INT takes no arguments");
    EXPECT_EQ(ErrorOf("DECIMAL", {"39"}),
              "DECIMAL precision must be from 1 to 38 (18 for a column), not 39");
    EXPECT_EQ(ErrorOf("DECIMAL", {"0"}),
              "DECIMAL precision must be from 1 to 38 (18 for a column), not 0");
    EXPECT_EQ(ErrorOf("DECIMAL", {"5", "6"}),
              "DECIMAL scale must be from 0 to its precision (5), not 6");
    EXPECT_EQ(ErrorOf("DECIMAL", {"5", "2", "1"}),
              "DECIMAL takes at most two arguments: DECIMAL(precision, scale)");
    EXPECT_EQ(ErrorOf("VARCHAR"), "VARCHAR needs one length, as in VARCHAR(20); TEXT has no limit");
    EXPECT_EQ(ErrorOf("VARCHAR", {"0"}), "VARCHAR length must be from 1 to 10485760, not 0");
    EXPECT_EQ(ErrorOf("VARCHAR", {"10485761"}),
              "VARCHAR length must be from 1 to 10485760, not 10485761");
    EXPECT_EQ(ErrorOf("VARCHAR", {"0x10"}), "type arguments must be whole numbers, not '0x10'");
}

TEST(LogicalTypeTest, UnknownNamesAreNotFound)
{
    EXPECT_EQ(FromSql("STRING").GetStatus().Code(), ErrorCode::kNotFound);
    EXPECT_EQ(ErrorOf("STRING"), "unknown type STRING");
}

TEST(LogicalTypeTest, ToStringReadsBack)
{
    const std::vector<LogicalType> types = {
        LogicalType::Boolean(),      LogicalType::SmallInt(), LogicalType::Integer(),
        LogicalType::BigInt(),       LogicalType::Real(),     LogicalType::Double(),
        LogicalType::Decimal(10, 2), LogicalType::Text(),     LogicalType::Varchar(20),
        LogicalType::Blob(),         LogicalType::Date(),     LogicalType::Time(),
        LogicalType::Timestamp()};
    for (const LogicalType &type : types)
    {
        const Result<LogicalType> parsed = LogicalType::Parse(type.ToString());
        ASSERT_TRUE(parsed.IsOk()) << type.ToString() << ": " << parsed.GetStatus();
        EXPECT_EQ(*parsed, type) << type.ToString();
    }
    EXPECT_EQ(LogicalType::Decimal(10, 2).ToString(), "DECIMAL(10, 2)");
    EXPECT_EQ(LogicalType::Varchar(20).ToString(), "VARCHAR(20)");
}

TEST(LogicalTypeTest, SizesFollowTheTypesChapter)
{
    EXPECT_EQ(LogicalType::Boolean().FixedSize(), 1u);
    EXPECT_EQ(LogicalType::SmallInt().FixedSize(), 2u);
    EXPECT_EQ(LogicalType::Integer().FixedSize(), 4u);
    EXPECT_EQ(LogicalType::Real().FixedSize(), 4u);
    EXPECT_EQ(LogicalType::Date().FixedSize(), 4u);
    EXPECT_EQ(LogicalType::BigInt().FixedSize(), 8u);
    EXPECT_EQ(LogicalType::Double().FixedSize(), 8u);
    EXPECT_EQ(LogicalType::Decimal(18, 4).FixedSize(), 8u);
    EXPECT_EQ(LogicalType::Time().FixedSize(), 8u);
    EXPECT_EQ(LogicalType::Timestamp().FixedSize(), 8u);
    EXPECT_TRUE(LogicalType::Text().IsVariableSize());
    EXPECT_TRUE(LogicalType::Varchar(3).IsVariableSize());
    EXPECT_TRUE(LogicalType::Blob().IsVariableSize());
    EXPECT_FALSE(LogicalType().IsVariableSize());
}

} // namespace
} // namespace mapsql
