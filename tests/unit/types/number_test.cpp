#include "types/number.h"

#include <gtest/gtest.h>

#include <cmath>
#include <limits>
#include <sstream>
#include <string>

namespace mapsql
{
namespace
{

// What a numeric literal becomes, as "TYPE value", or "error: message".
std::string Literal(std::string_view text, bool negative = false)
{
    const Result<Value> value = NumericLiteral(text, negative);
    if (!value.IsOk())
    {
        return "error: " + value.GetStatus().Message();
    }
    std::ostringstream out;
    out << *value;
    return out.str();
}

// The result of a conversion as text, or "error: message".
template <typename T>
std::string Show(const Result<T> &result)
{
    if (!result.IsOk())
    {
        return "error: " + result.GetStatus().Message();
    }
    if constexpr (std::is_same_v<T, double>)
    {
        return FormatDouble(*result);
    }
    else
    {
        return std::to_string(*result);
    }
}

// ----- Literals -------------------------------------------------------------------------------

TEST(NumericLiteralTest, IntegersAreBigInt)
{
    EXPECT_EQ(Literal("42"), "BIGINT 42");
    EXPECT_EQ(Literal("007"), "BIGINT 7");
    EXPECT_EQ(Literal("1_000_000"), "BIGINT 1000000");
    EXPECT_EQ(Literal("0"), "BIGINT 0");
    EXPECT_EQ(Literal("9223372036854775807"), "BIGINT 9223372036854775807");
}

TEST(NumericLiteralTest, IntegersCanBeHexadecimalOctalOrBinary)
{
    EXPECT_EQ(Literal("0xFF"), "BIGINT 255");
    EXPECT_EQ(Literal("0x_dead_beef"), "BIGINT 3735928559");
    EXPECT_EQ(Literal("0XfF"), "BIGINT 255");
    EXPECT_EQ(Literal("0o755"), "BIGINT 493");
    EXPECT_EQ(Literal("0b1010_0101"), "BIGINT 165");
    EXPECT_EQ(Literal("0x7FFFFFFFFFFFFFFF"), "BIGINT 9223372036854775807");
}

TEST(NumericLiteralTest, AFoldedMinusSignReachesTheSmallestBigInt)
{
    EXPECT_EQ(Literal("9223372036854775808", true), "BIGINT -9223372036854775808");
    EXPECT_EQ(Literal("0x8000000000000000", true), "BIGINT -9223372036854775808");
    EXPECT_EQ(Literal("5", true), "BIGINT -5");
    EXPECT_EQ(Literal("0", true), "BIGINT 0");
}

TEST(NumericLiteralTest, AnIntegerBeyondBigIntIsAnError)
{
    EXPECT_EQ(Literal("9223372036854775808"),
              "error: `9223372036854775808` is out of range for BIGINT "
              "(-9223372036854775808 to 9223372036854775807)");
    EXPECT_EQ(Literal("9223372036854775809", true),
              "error: `-9223372036854775809` is out of range for BIGINT "
              "(-9223372036854775808 to 9223372036854775807)");
    EXPECT_EQ(Literal("0xFFFF_FFFF_FFFF_FFFF"),
              "error: `0xFFFF_FFFF_FFFF_FFFF` is out of range for BIGINT "
              "(-9223372036854775808 to 9223372036854775807)");
    EXPECT_EQ(Literal("0x1_0000_0000_0000_0000"),
              "error: `0x1_0000_0000_0000_0000` is out of range for BIGINT "
              "(-9223372036854775808 to 9223372036854775807)");
}

TEST(NumericLiteralTest, DecimalsGetTheirDigitsAsPrecisionAndScale)
{
    EXPECT_EQ(Literal("3.14"), "DECIMAL(3, 2) 3.14");
    EXPECT_EQ(Literal("12.50"), "DECIMAL(4, 2) 12.50");
    EXPECT_EQ(Literal("100.00"), "DECIMAL(5, 2) 100.00");
    EXPECT_EQ(Literal("1_000.5"), "DECIMAL(5, 1) 1000.5");
    EXPECT_EQ(Literal("5."), "DECIMAL(1, 0) 5");
}

TEST(NumericLiteralTest, LeadingZerosDontCountTowardTheDecimalsPrecision)
{
    EXPECT_EQ(Literal("0.05"), "DECIMAL(2, 2) 0.05");
    EXPECT_EQ(Literal(".5"), "DECIMAL(1, 1) 0.5");
    EXPECT_EQ(Literal("007.5"), "DECIMAL(2, 1) 7.5");
    EXPECT_EQ(Literal("0.0"), "DECIMAL(1, 1) 0.0");
    EXPECT_EQ(Literal("000.000"), "DECIMAL(3, 3) 0.000");
    EXPECT_EQ(Literal("0."), "DECIMAL(1, 0) 0"); // a precision is at least 1
}

TEST(NumericLiteralTest, ANegativeDecimalKeepsItsType)
{
    EXPECT_EQ(Literal("3.14", true), "DECIMAL(3, 2) -3.14");
    EXPECT_EQ(Literal("0.0", true), "DECIMAL(1, 1) 0.0");
}

TEST(NumericLiteralTest, DecimalsOfUpTo18DigitsStayExact)
{
    EXPECT_EQ(Literal("123456789.123456789"), "DECIMAL(18, 9) 123456789.123456789");
    EXPECT_EQ(Literal("0.123456789012345678"), "DECIMAL(18, 18) 0.123456789012345678");
    EXPECT_EQ(Literal("999999999999999999."), "DECIMAL(18, 0) 999999999999999999");
}

TEST(NumericLiteralTest, DecimalsOfMoreThan18DigitsAreDouble)
{
    EXPECT_EQ(Literal("1234567890.123456789"), "DOUBLE 1234567890.1234567");
    EXPECT_EQ(Literal("0.1234567890123456789"), "DOUBLE 0.12345678901234568");
    EXPECT_EQ(Literal("1.0000000000000000000"), "DOUBLE 1.0");
}

TEST(NumericLiteralTest, NumbersWithAnExponentAreDouble)
{
    EXPECT_EQ(Literal("1e6"), "DOUBLE 1000000.0");
    EXPECT_EQ(Literal("2.5E-3"), "DOUBLE 0.0025");
    EXPECT_EQ(Literal("6.022_140e23"), "DOUBLE 6.02214e+23");
    EXPECT_EQ(Literal("1e+2"), "DOUBLE 100.0");
    EXPECT_EQ(Literal("1.5e3", true), "DOUBLE -1500.0");
}

TEST(NumericLiteralTest, ADoubleTooLargeIsAnErrorAndOneTooSmallIsZero)
{
    EXPECT_EQ(Literal("1e400"),
              "error: `1e400` is out of range for DOUBLE (about -1.8e308 to 1.8e308)");
    EXPECT_EQ(Literal("1e400", true),
              "error: `-1e400` is out of range for DOUBLE (about -1.8e308 to 1.8e308)");
    EXPECT_EQ(Literal("1e-400"), "DOUBLE 0.0");
    EXPECT_EQ(Literal("1e-400", true), "DOUBLE 0.0"); // no negative zero
    EXPECT_EQ(Literal("0e0", true), "DOUBLE 0.0");
}

TEST(NumericLiteralTest, TextThatIsntALiteralIsASyntaxError)
{
    // The lexer only produces well-formed tokens, so this guards against misuse.
    EXPECT_EQ(Literal("12abc"), "error: `12abc` isn't a number");
    EXPECT_EQ(Literal("-5"), "error: `-5` isn't a number");
}

// ----- Text to numbers (CAST) -----------------------------------------------------------------

TEST(TextToNumberTest, TextMayHaveASignAndSurroundingWhitespace)
{
    EXPECT_EQ(Show(TextToInteger("42", TypeId::kInteger)), "42");
    EXPECT_EQ(Show(TextToInteger(" -42 ", TypeId::kInteger)), "-42");
    EXPECT_EQ(Show(TextToInteger("+7", TypeId::kSmallInt)), "7");
    EXPECT_EQ(Show(TextToInteger("\t0x1F\n", TypeId::kBigInt)), "31");
    EXPECT_EQ(Show(TextToInteger("-0b101", TypeId::kBigInt)), "-5");
}

TEST(TextToNumberTest, AnyNumberFormConvertsToAnInteger)
{
    EXPECT_EQ(Show(TextToInteger("1e3", TypeId::kInteger)), "1000");
    EXPECT_EQ(Show(TextToInteger("2.5", TypeId::kInteger)), "3");
    EXPECT_EQ(Show(TextToInteger("-2.5", TypeId::kInteger)), "-3");
    EXPECT_EQ(Show(TextToInteger("2.4999", TypeId::kInteger)), "2");
    EXPECT_EQ(Show(TextToInteger("0.5", TypeId::kInteger)), "1");
    EXPECT_EQ(Show(TextToInteger("0.05", TypeId::kInteger)), "0");
    EXPECT_EQ(Show(TextToInteger("1e-400", TypeId::kInteger)), "0");
    EXPECT_EQ(Show(TextToInteger("-9223372036854775808", TypeId::kBigInt)), "-9223372036854775808");
}

TEST(TextToNumberTest, AnIntegerOutOfTheTypesRangeIsAnError)
{
    EXPECT_EQ(Show(TextToInteger("32768", TypeId::kSmallInt)),
              "error: `'32768'` is out of range for SMALLINT (-32768 to 32767)");
    EXPECT_EQ(Show(TextToInteger("-2147483649", TypeId::kInteger)),
              "error: `'-2147483649'` is out of range for INTEGER (-2147483648 to 2147483647)");
    EXPECT_EQ(Show(TextToInteger("32767.5", TypeId::kSmallInt)),
              "error: `'32767.5'` is out of range for SMALLINT (-32768 to 32767)");
    EXPECT_EQ(Show(TextToInteger("1e19", TypeId::kBigInt)),
              "error: `'1e19'` is out of range for BIGINT "
              "(-9223372036854775808 to 9223372036854775807)");
}

TEST(TextToNumberTest, TextThatIsntANumberIsAnError)
{
    for (const char *text : {"", " ", "abc", "1_000", "1 2", "--1", "+-1", "- 1", "0x", "1e", "1e+",
                             ".", "1.2.3", "0x1G", "١٢", "1,5", "NaN", "inf", "1e1.5"})
    {
        EXPECT_EQ(Show(TextToInteger(text, TypeId::kBigInt)),
                  "error: `'" + std::string(text) + "'` isn't a number")
            << text;
    }
}

TEST(TextToNumberTest, ALongTextIsShortenedInTheMessage)
{
    EXPECT_EQ(Show(TextToInteger(std::string(50, 'x'), TypeId::kBigInt)),
              "error: `'" + std::string(40, 'x') + "...'` isn't a number");
}

TEST(TextToNumberTest, DecimalsRoundToTheirScale)
{
    const LogicalType money = LogicalType::Decimal(10, 2);
    EXPECT_EQ(Show(TextToDecimal("12.345", money)), "1235");
    EXPECT_EQ(Show(TextToDecimal("-12.345", money)), "-1235");
    EXPECT_EQ(Show(TextToDecimal("12.344", money)), "1234");
    EXPECT_EQ(Show(TextToDecimal("7", money)), "700");
    EXPECT_EQ(Show(TextToDecimal("1.5e2", money)), "15000");
    EXPECT_EQ(Show(TextToDecimal("0x10", money)), "1600");
}

TEST(TextToNumberTest, ADecimalWithTooManyDigitsIsAnError)
{
    EXPECT_EQ(Show(TextToDecimal("1000", LogicalType::Decimal(5, 2))),
              "error: `'1000'` is out of range for DECIMAL(5, 2) (-999.99 to 999.99)");
    EXPECT_EQ(Show(TextToDecimal("999.995", LogicalType::Decimal(5, 2))),
              "error: `'999.995'` is out of range for DECIMAL(5, 2) (-999.99 to 999.99)");
    EXPECT_EQ(Show(TextToDecimal("1", LogicalType::Decimal(3, 3))),
              "error: `'1'` is out of range for DECIMAL(3, 3) (-0.999 to 0.999)");
}

TEST(TextToNumberTest, FloatsReadTheNearestValue)
{
    EXPECT_EQ(Show(TextToFloat("0.1", TypeId::kDouble)), "0.1");
    EXPECT_EQ(Show(TextToFloat(" -1.5e300 ", TypeId::kDouble)), "-1.5e+300");
    EXPECT_EQ(Show(TextToFloat("0xFF", TypeId::kDouble)), "255.0");
    EXPECT_EQ(Show(TextToFloat("-0", TypeId::kDouble)), "0.0"); // no negative zero
    EXPECT_EQ(*TextToFloat("0.1", TypeId::kReal), static_cast<double>(0.1f));
}

TEST(TextToNumberTest, AFloatOutOfRangeIsAnError)
{
    EXPECT_EQ(Show(TextToFloat("1e309", TypeId::kDouble)),
              "error: `'1e309'` is out of range for DOUBLE (about -1.8e308 to 1.8e308)");
    EXPECT_EQ(Show(TextToFloat("1e39", TypeId::kReal)),
              "error: `'1e39'` is out of range for REAL (about -3.4e38 to 3.4e38)");
    EXPECT_EQ(Show(TextToFloat("1e-400", TypeId::kDouble)), "0.0");
}

// ----- Conversions between numeric types ------------------------------------------------------

TEST(NumberConversionTest, IntegersNarrowWithinRange)
{
    EXPECT_EQ(Show(IntegerToInteger(32767, TypeId::kSmallInt)), "32767");
    EXPECT_EQ(Show(IntegerToInteger(-32769, TypeId::kSmallInt)),
              "error: -32769 is out of range for SMALLINT (-32768 to 32767)");
    EXPECT_EQ(Show(IntegerToInteger(std::numeric_limits<std::int64_t>::min(), TypeId::kBigInt)),
              "-9223372036854775808");
}

TEST(NumberConversionTest, DecimalsRoundHalfAwayFromZeroToIntegers)
{
    EXPECT_EQ(Show(DecimalToInteger(25, 1, TypeId::kInteger)), "3");
    EXPECT_EQ(Show(DecimalToInteger(-25, 1, TypeId::kInteger)), "-3");
    EXPECT_EQ(Show(DecimalToInteger(249, 2, TypeId::kInteger)), "2");
    EXPECT_EQ(Show(DecimalToInteger(4, 1, TypeId::kInteger)), "0");
    EXPECT_EQ(Show(DecimalToInteger(1234, 0, TypeId::kSmallInt)), "1234");
    EXPECT_EQ(Show(DecimalToInteger(3276750, 2, TypeId::kSmallInt)),
              "error: 32767.50 is out of range for SMALLINT (-32768 to 32767)");
    EXPECT_EQ(Show(DecimalToInteger(-999'999'999'999'999'999, 18, TypeId::kBigInt)), "-1");
}

TEST(NumberConversionTest, FloatsRoundHalfAwayFromZeroToIntegers)
{
    EXPECT_EQ(Show(FloatToInteger(2.5, TypeId::kInteger)), "3");
    EXPECT_EQ(Show(FloatToInteger(-2.5, TypeId::kInteger)), "-3");
    EXPECT_EQ(Show(FloatToInteger(2.4999, TypeId::kInteger)), "2");
    EXPECT_EQ(Show(FloatToInteger(-9223372036854775808.0, TypeId::kBigInt)),
              "-9223372036854775808");
    // 2^63 is the first double beyond BIGINT.
    EXPECT_EQ(Show(FloatToInteger(9223372036854775808.0, TypeId::kBigInt)),
              "error: 9.223372036854776e+18 is out of range for BIGINT "
              "(-9223372036854775808 to 9223372036854775807)");
    EXPECT_EQ(Show(FloatToInteger(2147483647.5, TypeId::kInteger)),
              "error: 2147483647.5 is out of range for INTEGER (-2147483648 to 2147483647)");
    EXPECT_EQ(Show(FloatToInteger(-2147483648.4, TypeId::kInteger)), "-2147483648");
}

TEST(NumberConversionTest, IntegersBecomeDecimalsWhenTheyFit)
{
    EXPECT_EQ(Show(IntegerToDecimal(42, LogicalType::Decimal(5, 2))), "4200");
    EXPECT_EQ(Show(IntegerToDecimal(-999, LogicalType::Decimal(5, 2))), "-99900");
    EXPECT_EQ(Show(IntegerToDecimal(1000, LogicalType::Decimal(5, 2))),
              "error: 1000 is out of range for DECIMAL(5, 2) (-999.99 to 999.99)");
    EXPECT_EQ(Show(IntegerToDecimal(std::numeric_limits<std::int64_t>::max(),
                                    LogicalType::Decimal(18, 2))),
              "error: 9223372036854775807 is out of range for DECIMAL(18, 2) "
              "(-9999999999999999.99 to 9999999999999999.99)");
}

TEST(NumberConversionTest, DecimalsChangeScaleRoundingHalfAwayFromZero)
{
    EXPECT_EQ(Show(DecimalToDecimal(12345, 3, LogicalType::Decimal(10, 2))), "1235");
    EXPECT_EQ(Show(DecimalToDecimal(-12345, 3, LogicalType::Decimal(10, 2))), "-1235");
    EXPECT_EQ(Show(DecimalToDecimal(1234, 2, LogicalType::Decimal(10, 4))), "123400");
    EXPECT_EQ(Show(DecimalToDecimal(99999, 2, LogicalType::Decimal(4, 1))),
              "error: 999.99 is out of range for DECIMAL(4, 1) (-999.9 to 999.9)");
    EXPECT_EQ(Show(DecimalToDecimal(999'999'999'999'999'999, 0, LogicalType::Decimal(18, 1))),
              "error: 999999999999999999 is out of range for DECIMAL(18, 1) "
              "(-99999999999999999.9 to 99999999999999999.9)");
}

TEST(NumberConversionTest, FloatsBecomeDecimalsByTheirShortestText)
{
    const LogicalType money = LogicalType::Decimal(10, 2);
    // The double nearest 1.005 is a little less than 1.005, but it prints as 1.005.
    EXPECT_EQ(Show(FloatToDecimal(1.005, money)), "101");
    EXPECT_EQ(Show(FloatToDecimal(-1.005, money)), "-101");
    EXPECT_EQ(Show(FloatToDecimal(0.1, money)), "10");
    EXPECT_EQ(Show(FloatToDecimal(1e-300, money)), "0");
    EXPECT_EQ(Show(FloatToDecimal(1e300, money)),
              "error: 1e+300 is out of range for DECIMAL(10, 2) (-99999999.99 to 99999999.99)");
}

TEST(NumberConversionTest, DecimalsBecomeFloats)
{
    EXPECT_EQ(DecimalToFloat(1234, 2), 12.34);
    EXPECT_EQ(DecimalToFloat(-5, 1), -0.5);
    EXPECT_EQ(DecimalToFloat(999'999'999'999'999'999, 18), 0.999999999999999999);
}

TEST(NumberConversionTest, DoublesRoundToReal)
{
    EXPECT_EQ(Show(FloatToReal(0.1)), FormatDouble(static_cast<double>(0.1f)));
    const double largest = std::numeric_limits<float>::max();
    EXPECT_EQ(*FloatToReal(largest), largest);
    // Just below the point where rounding would reach infinity, the largest float.
    EXPECT_EQ(*FloatToReal(std::nextafter(std::ldexp(1.0, 128) - std::ldexp(1.0, 103), 0.0)),
              largest);
    EXPECT_EQ(*FloatToReal(-largest), -largest);
    EXPECT_FALSE(std::signbit(*FloatToReal(-1e-50))); // rounds to zero, and zero has no sign
    EXPECT_EQ(Show(FloatToReal(std::ldexp(1.0, 128) - std::ldexp(1.0, 103))),
              "error: 3.4028235677973366e+38 is out of range for REAL (about -3.4e38 to 3.4e38)");
    EXPECT_EQ(Show(FloatToReal(-1e300)),
              "error: -1e+300 is out of range for REAL (about -3.4e38 to 3.4e38)");
}

// ----- Writing numbers ------------------------------------------------------------------------

TEST(FormatNumberTest, DecimalsShowExactlyTheirScale)
{
    EXPECT_EQ(FormatDecimal(1230, 2), "12.30");
    EXPECT_EQ(FormatDecimal(-5, 2), "-0.05");
    EXPECT_EQ(FormatDecimal(0, 3), "0.000");
    EXPECT_EQ(FormatDecimal(42, 0), "42");
    EXPECT_EQ(FormatDecimal(std::numeric_limits<std::int64_t>::min(), 18), "-9.223372036854775808");
}

TEST(FormatNumberTest, FloatsShowTheShortestTextThatReadsBack)
{
    EXPECT_EQ(FormatDouble(0.1), "0.1");
    EXPECT_EQ(FormatDouble(0.1 + 0.2), "0.30000000000000004");
    EXPECT_EQ(FormatDouble(-1234.5), "-1234.5");
    EXPECT_EQ(FormatReal(0.1f), "0.1");
    EXPECT_EQ(FormatReal(16777216.0f), "16777216.0");
}

TEST(FormatNumberTest, WholeFloatsEndInPointZero)
{
    EXPECT_EQ(FormatDouble(3), "3.0");
    EXPECT_EQ(FormatDouble(-1e6), "-1000000.0");
    EXPECT_EQ(FormatDouble(0), "0.0");
    EXPECT_EQ(FormatDouble(-0.0), "0.0");
}

TEST(FormatNumberTest, FloatsUseExponentsBelow0_0001AndFrom10ToThe16)
{
    EXPECT_EQ(FormatDouble(0.0001), "0.0001");
    EXPECT_EQ(FormatDouble(0.00001), "1e-05");
    EXPECT_EQ(FormatDouble(0.000015), "1.5e-05");
    EXPECT_EQ(FormatDouble(9999999999999998.0), "9999999999999998.0");
    EXPECT_EQ(FormatDouble(1e16), "1e+16");
    EXPECT_EQ(FormatDouble(-2.5e300), "-2.5e+300");
    EXPECT_EQ(FormatDouble(std::numeric_limits<double>::denorm_min()), "5e-324");
}

TEST(FormatNumberTest, PowersOfTenCoverEveryDecimalScale)
{
    EXPECT_EQ(PowerOfTen(0), 1);
    EXPECT_EQ(PowerOfTen(18), 1'000'000'000'000'000'000);
    EXPECT_EQ(MinOf(TypeId::kSmallInt), -32768);
    EXPECT_EQ(MaxOf(TypeId::kInteger), 2147483647);
}

} // namespace
} // namespace mapsql
