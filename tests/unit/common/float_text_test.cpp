#include "common/float_text.h"

#include <gtest/gtest.h>

#include <clocale>
#include <cmath>
#include <limits>
#include <string>

namespace mapsql
{
namespace
{

TEST(FloatTextTest, ReadsEveryForm)
{
    EXPECT_EQ(ParseFloatText("0"), 0.0);
    EXPECT_EQ(ParseFloatText("42"), 42.0);
    EXPECT_EQ(ParseFloatText("1.5"), 1.5);
    EXPECT_EQ(ParseFloatText(".5"), 0.5);
    EXPECT_EQ(ParseFloatText("5."), 5.0);
    EXPECT_EQ(ParseFloatText("-12.5e3"), -12500.0);
    EXPECT_EQ(ParseFloatText("2.5E-3"), 0.0025);
    EXPECT_EQ(ParseFloatText("1e+300"), 1e300);
}

TEST(FloatTextTest, RoundsToTheNearestDouble)
{
    EXPECT_EQ(ParseFloatText("0.1"), 0.1);
    EXPECT_EQ(ParseFloatText("0.30000000000000004"), 0.1 + 0.2);
    // 2^53 + 1 lies halfway between two doubles; the tie goes to the even one, 2^53.
    EXPECT_EQ(ParseFloatText("9007199254740993"), 9007199254740992.0);
    EXPECT_EQ(ParseFloatText("1.7976931348623157e308"), std::numeric_limits<double>::max());
    EXPECT_EQ(ParseFloatText("4.9e-324"), std::numeric_limits<double>::denorm_min());
}

TEST(FloatTextTest, TooLargeIsInfiniteAndTooSmallIsZero)
{
    EXPECT_EQ(ParseFloatText("1e400"), std::numeric_limits<double>::infinity());
    EXPECT_EQ(ParseFloatText("-1e400"), -std::numeric_limits<double>::infinity());
    EXPECT_EQ(ParseFloatText("1e-400"), 0.0);
    EXPECT_TRUE(std::signbit(ParseFloatText("-1e-400")));
    // Exponents beyond any integer type still work.
    EXPECT_EQ(ParseFloatText("1e99999999999999999999"), std::numeric_limits<double>::infinity());
    EXPECT_EQ(ParseFloatText("1e-99999999999999999999"), 0.0);
    EXPECT_EQ(ParseFloatText("0e99999999999999999999"), 0.0);
}

TEST(FloatTextTest, FloatsRoundOnceFromTheText)
{
    EXPECT_EQ(ParseFloatTextAsFloat("0.1"), 0.1f);
    EXPECT_EQ(ParseFloatTextAsFloat("3.4028235e38"), std::numeric_limits<float>::max());
    EXPECT_EQ(ParseFloatTextAsFloat("1e39"), std::numeric_limits<float>::infinity());
    // Rounding to a double first would give the tie 1 + 2^-24, which then rounds down to 1. The
    // text is a little above that tie, so the nearest float is the next one up.
    EXPECT_EQ(ParseFloatTextAsFloat("1.0000000596046448"), 1.00000012f);
}

TEST(FloatTextTest, IgnoresTheLocalesDecimalPoint)
{
    // A program embedding MapSQL may switch to a locale whose decimal point is a comma.
    const std::string saved = std::setlocale(LC_NUMERIC, nullptr);
    bool switched = false;
    for (const char *name : {"de_DE.UTF-8", "de_DE.utf8", "fr_FR.UTF-8", "German_Germany.1252"})
    {
        if (std::setlocale(LC_NUMERIC, name) != nullptr)
        {
            switched = true;
            break;
        }
    }
    if (!switched)
    {
        GTEST_SKIP() << "no locale with a decimal comma is installed";
    }
    const double value = ParseFloatText("1.5");
    std::setlocale(LC_NUMERIC, saved.c_str());
    EXPECT_EQ(value, 1.5);
}

} // namespace
} // namespace mapsql
