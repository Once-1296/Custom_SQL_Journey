#include "common/int128.h"

#include "support/random.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <random>
#include <string>
#include <vector>

namespace mapsql
{
namespace
{

// Numbers are written as text here, read with TextOf's inverse: digits, perhaps a minus.
Int128 Of(const std::string &text)
{
    const bool negative = text[0] == '-';
    Int128 value;
    for (std::size_t i = negative ? 1 : 0; i < text.size(); ++i)
    {
        Int128::Multiply(value, 10, value);
        Int128::Add(value, text[i] - '0', value);
    }
    if (negative)
    {
        Int128::Subtract(0, value, value);
    }
    return value;
}

std::string TextOf(Int128 value)
{
    return value.ToString(0);
}

const std::string kMax = "170141183460469231731687303715884105727";  // 2^127 - 1
const std::string kMin = "-170141183460469231731687303715884105728"; // -2^127

TEST(Int128Test, ShowsItsDigitsAtAScale)
{
    EXPECT_EQ(Int128(0).ToString(0), "0");
    EXPECT_EQ(Int128(-1230).ToString(2), "-12.30");
    EXPECT_EQ(Int128(5).ToString(3), "0.005");
    EXPECT_EQ(Int128(-5).ToString(1), "-0.5");
    EXPECT_EQ(Of(kMax).ToString(0), kMax);
    EXPECT_EQ(Of(kMin).ToString(0), kMin);
    EXPECT_EQ(Of("12345678901234567890123").ToString(4), "1234567890123456789.0123");
}

TEST(Int128Test, AddAndSubtractReportOverflow)
{
    Int128 result;
    EXPECT_TRUE(Int128::Add(Of("9223372036854775807"), 1, result));
    EXPECT_EQ(TextOf(result), "9223372036854775808"); // a carry into the high word
    EXPECT_TRUE(Int128::Add(-1, 1, result));
    EXPECT_EQ(TextOf(result), "0");
    EXPECT_FALSE(Int128::Add(Of(kMax), 1, result));
    EXPECT_FALSE(Int128::Add(Of(kMin), -1, result));
    EXPECT_TRUE(Int128::Subtract(0, Of(kMax), result));
    EXPECT_EQ(TextOf(result), "-" + kMax);
    EXPECT_FALSE(Int128::Subtract(0, Of(kMin), result));
    EXPECT_FALSE(Int128::Subtract(Of(kMin), 1, result));
}

TEST(Int128Test, MultiplyReportsOverflow)
{
    Int128 result;
    EXPECT_TRUE(Int128::Multiply(Of("-9223372036854775808"), Of("9223372036854775808"), result));
    EXPECT_EQ(TextOf(result), "-85070591730234615865843651857942052864"); // -2^126
    EXPECT_TRUE(Int128::Multiply(Of("-85070591730234615865843651857942052864"), 2, result));
    EXPECT_EQ(TextOf(result), kMin);
    EXPECT_FALSE(Int128::Multiply(Of("85070591730234615865843651857942052864"), 2, result));
    EXPECT_FALSE(Int128::Multiply(Of("18446744073709551616"), Of("18446744073709551616"), result));
    EXPECT_TRUE(Int128::Multiply(-3, -4, result));
    EXPECT_EQ(TextOf(result), "12");
}

TEST(Int128Test, DivisionRoundsHalfAwayFromZero)
{
    Int128 result;
    const auto divided = [&](const std::string &a, const std::string &b)
    {
        EXPECT_TRUE(Int128::DivideRounded(Of(a), Of(b), result));
        return TextOf(result);
    };
    EXPECT_EQ(divided("7", "2"), "4");
    EXPECT_EQ(divided("-7", "2"), "-4");
    EXPECT_EQ(divided("7", "-3"), "-2");
    EXPECT_EQ(divided("5", "10"), "1");
    EXPECT_EQ(divided("4", "10"), "0");
    EXPECT_EQ(divided("-15", "10"), "-2");
    EXPECT_EQ(divided(kMax, "1000000000000000000"), "170141183460469231732");
    EXPECT_EQ(divided(kMin, kMax), "-1");
    EXPECT_FALSE(Int128::DivideRounded(Of(kMin), -1, result)); // 2^127 doesn't fit
}

TEST(Int128Test, CountsDigits)
{
    EXPECT_TRUE(Of("99999999999999999999").HasAtMostDigits(20));
    EXPECT_FALSE(Of("100000000000000000000").HasAtMostDigits(20));
    EXPECT_TRUE(Of("-99999999999999999999").HasAtMostDigits(20));
    EXPECT_FALSE(Of("-100000000000000000000").HasAtMostDigits(20));
    EXPECT_TRUE(Of("99999999999999999999999999999999999999").HasAtMostDigits(38));
    EXPECT_FALSE(Of(kMax).HasAtMostDigits(38));
    EXPECT_EQ(TextOf(Int128::PowerOfTen(38)), "1" + std::string(38, '0'));
}

TEST(Int128Test, ConvertsToTheNearestDouble)
{
    EXPECT_EQ(Int128(-1230).ToDouble(2), -12.3);
    EXPECT_EQ(Of("12345678901234567890123").ToDouble(3), 12345678901234567890.123);
    EXPECT_EQ(Int128(0).ToDouble(5), 0.0);
}

// The 16 bytes compare as the numbers do, byte by byte, and read back as the same number.
TEST(Int128Test, EncodingKeepsOrderAndValue)
{
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    std::mt19937_64 rng(seed);
    std::vector<Int128> numbers = {
        Of(kMin), Of(kMax), 0, -1, 1, Of("-18446744073709551616"), Of("18446744073709551615")};
    for (int i = 0; i < 2000; ++i)
    {
        numbers.push_back(Int128::FromWords(rng(), rng() >> (rng() % 64)));
    }
    for (const Int128 a : numbers)
    {
        ASSERT_EQ(Int128::Decode(a.Encode()), a) << TextOf(a);
        ASSERT_EQ(a.Encode().size(), 16u);
    }
    std::vector<Int128> by_number = numbers;
    std::sort(by_number.begin(), by_number.end());
    std::vector<Int128> by_bytes = numbers;
    std::sort(by_bytes.begin(), by_bytes.end(),
              [](Int128 a, Int128 b) { return a.Encode() < b.Encode(); });
    EXPECT_EQ(by_number, by_bytes);
}

} // namespace
} // namespace mapsql
