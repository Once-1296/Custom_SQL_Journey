#include "types/number.h"

#include "common/checked_math.h"
#include "common/float_text.h"
#include "common/sql_text.h"

#include <algorithm>
#include <cassert>
#include <charconv>
#include <cmath>
#include <limits>
#include <optional>

namespace mapsql
{
namespace
{

constexpr std::int64_t kPowersOfTen[] = {
    1,
    10,
    100,
    1'000,
    10'000,
    100'000,
    1'000'000,
    10'000'000,
    100'000'000,
    1'000'000'000,
    10'000'000'000,
    100'000'000'000,
    1'000'000'000'000,
    10'000'000'000'000,
    100'000'000'000'000,
    1'000'000'000'000'000,
    10'000'000'000'000'000,
    100'000'000'000'000'000,
    1'000'000'000'000'000'000,
};

// A number read from text, exactly: -1^negative × digits × 10^exponent.
struct ExactNumber
{
    bool negative = false;
    std::string digits; // decimal digits without leading zeros; empty for zero
    std::int64_t exponent = 0;
    int fraction_digits = 0; // digits written after the point, for typing literals
    bool has_point = false;
    bool has_exponent = false;
};

int DigitValue(char c, int base) noexcept
{
    int value = 99;
    if (c >= '0' && c <= '9')
    {
        value = c - '0';
    }
    else if (c >= 'a' && c <= 'f')
    {
        value = c - 'a' + 10;
    }
    else if (c >= 'A' && c <= 'F')
    {
        value = c - 'A' + 10;
    }
    return value < base ? value : -1;
}

// decimal = decimal × factor + addend, on a string of decimal digits (most significant first).
void MultiplyAdd(std::string &decimal, int factor, int addend)
{
    int carry = addend;
    for (auto digit = decimal.rbegin(); digit != decimal.rend(); ++digit)
    {
        const int value = (*digit - '0') * factor + carry;
        *digit = static_cast<char>('0' + value % 10);
        carry = value / 10;
    }
    for (; carry > 0; carry /= 10)
    {
        decimal.insert(decimal.begin(), static_cast<char>('0' + carry % 10));
    }
}

// Reads a run of digits in `base` starting at text[pos], appending their decimal digits to `out`
// (for base 10) or folding them into `out` (other bases). With `underscores`, one `_` may sit
// between two digits. Returns the number of digits read; -1 if an underscore is misplaced.
int ReadDigits(std::string_view text, std::size_t &pos, int base, bool underscores,
               std::string &out)
{
    int count = 0;
    while (pos < text.size())
    {
        const char c = text[pos];
        if (c == '_' && underscores && count > 0)
        {
            if (pos + 1 >= text.size() || DigitValue(text[pos + 1], base) < 0)
            {
                return -1;
            }
            ++pos;
            continue;
        }
        const int value = DigitValue(c, base);
        if (value < 0)
        {
            break;
        }
        if (base == 10)
        {
            out += c;
        }
        else
        {
            MultiplyAdd(out, base, value);
        }
        ++count;
        ++pos;
    }
    return count;
}

// Reads a number in literal syntax (docs/reference/lexical-structure.md). The literal form allows
// underscores; the CAST form doesn't, but allows a sign and surrounding whitespace.
std::optional<ExactNumber> ScanNumber(std::string_view text, bool cast_form)
{
    ExactNumber number;
    std::size_t pos = 0;
    if (cast_form)
    {
        while (pos < text.size() && IsSqlSpace(text[pos]))
        {
            ++pos;
        }
        if (pos < text.size() && (text[pos] == '+' || text[pos] == '-'))
        {
            number.negative = text[pos] == '-';
            ++pos;
        }
    }
    const bool underscores = !cast_form;
    std::string digits;
    const char prefix = pos + 1 < text.size() && text[pos] == '0' ? text[pos + 1] : '\0';
    const int base = prefix == 'x' || prefix == 'X'   ? 16
                     : prefix == 'o' || prefix == 'O' ? 8
                     : prefix == 'b' || prefix == 'B' ? 2
                                                      : 10;
    if (base != 10)
    {
        pos += 2;
        if (underscores && pos < text.size() && text[pos] == '_')
        {
            ++pos; // allowed right after the prefix: 0x_dead_beef
        }
        if (ReadDigits(text, pos, base, underscores, digits) <= 0)
        {
            return std::nullopt;
        }
    }
    else
    {
        const int integer_digits = ReadDigits(text, pos, 10, underscores, digits);
        if (integer_digits < 0)
        {
            return std::nullopt;
        }
        int fraction_digits = 0;
        if (pos < text.size() && text[pos] == '.')
        {
            number.has_point = true;
            ++pos;
            if (pos < text.size() && text[pos] != '_')
            {
                fraction_digits = ReadDigits(text, pos, 10, underscores, digits);
            }
            if (fraction_digits < 0)
            {
                return std::nullopt;
            }
        }
        if (integer_digits + fraction_digits == 0)
        {
            return std::nullopt;
        }
        number.fraction_digits = fraction_digits;
        std::int64_t exponent = 0;
        if (pos < text.size() && (text[pos] == 'e' || text[pos] == 'E'))
        {
            number.has_exponent = true;
            ++pos;
            bool negative = false;
            if (pos < text.size() && (text[pos] == '+' || text[pos] == '-'))
            {
                negative = text[pos] == '-';
                ++pos;
            }
            std::string exponent_digits;
            if (ReadDigits(text, pos, 10, underscores, exponent_digits) <= 0)
            {
                return std::nullopt;
            }
            // Saturate: no number can be written with more than a trillion digits, so beyond
            // that every exponent gives zero or a value out of every range alike.
            for (const char c : exponent_digits)
            {
                exponent = std::min<std::int64_t>(exponent * 10 + (c - '0'), 1'000'000'000'000);
            }
            exponent = negative ? -exponent : exponent;
        }
        number.exponent = exponent - fraction_digits;
    }
    if (cast_form)
    {
        while (pos < text.size() && IsSqlSpace(text[pos]))
        {
            ++pos;
        }
    }
    if (pos != text.size())
    {
        return std::nullopt;
    }
    const std::size_t first = digits.find_first_not_of('0');
    number.digits = first == std::string::npos ? "" : digits.substr(first);
    return number;
}

// The value × 10^scale as an integer, rounded half away from zero; nullopt if that is out of
// std::int64_t's range.
std::optional<std::int64_t> ScaledInteger(const ExactNumber &number, int scale)
{
    if (number.digits.empty())
    {
        return 0;
    }
    const std::int64_t shift = number.exponent + scale;
    const auto length = static_cast<std::int64_t>(number.digits.size());
    // The integer part's digits, and whether the first digit dropped rounds it up.
    const std::int64_t kept = std::min(length, length + shift);
    if (kept + std::max<std::int64_t>(shift, 0) > 19)
    {
        return std::nullopt; // at least 10^19, beyond every std::int64_t
    }
    std::uint64_t magnitude = 0;
    for (std::int64_t i = 0; i < kept; ++i)
    {
        magnitude = magnitude * 10 +
                    static_cast<std::uint64_t>(number.digits[static_cast<std::size_t>(i)] - '0');
    }
    for (std::int64_t i = 0; i < shift; ++i)
    {
        magnitude *= 10; // at most 19 digits in all, so this can't wrap around
    }
    if (kept >= 0 && kept < length && number.digits[static_cast<std::size_t>(kept)] >= '5')
    {
        ++magnitude;
    }
    constexpr auto kMaxMagnitude = std::uint64_t{1} << 63;
    if (magnitude > (number.negative ? kMaxMagnitude : kMaxMagnitude - 1))
    {
        return std::nullopt;
    }
    return number.negative ? static_cast<std::int64_t>(~magnitude + 1)
                           : static_cast<std::int64_t>(magnitude);
}

// The nearest double (or float, for REAL): possibly infinite.
double NearestFloat(const ExactNumber &number, TypeId float_type)
{
    const std::string text = (number.negative ? "-" : "") +
                             (number.digits.empty() ? std::string("0") : number.digits) + "e" +
                             std::to_string(number.exponent);
    const double value =
        float_type == TypeId::kReal ? ParseFloatTextAsFloat(text) : ParseFloatText(text);
    return value == 0 ? 0.0 : value; // no negative zero
}

std::string RangeOf(LogicalType type)
{
    switch (type.Id())
    {
    case TypeId::kSmallInt:
    case TypeId::kInteger:
    case TypeId::kBigInt:
        return std::to_string(MinOf(type.Id())) + " to " + std::to_string(MaxOf(type.Id()));
    case TypeId::kDecimal:
    {
        if (type.IsWideDecimal())
        {
            Int128 largest;
            Int128::Subtract(Int128::PowerOfTen(type.Precision()), 1, largest);
            Int128 smallest;
            Int128::Subtract(0, largest, smallest);
            return smallest.ToString(type.Scale()) + " to " + largest.ToString(type.Scale());
        }
        const std::int64_t largest = PowerOfTen(type.Precision()) - 1;
        return FormatDecimal(-largest, type.Scale()) + " to " +
               FormatDecimal(largest, type.Scale());
    }
    case TypeId::kReal:
        return "about -3.4e38 to 3.4e38";
    case TypeId::kDouble:
        return "about -1.8e308 to 1.8e308";
    default:
        return "?";
    }
}

Status OutOfRange(std::string_view what, LogicalType type)
{
    return Status(ErrorCode::kDataError, std::string(what) + " is out of range for " +
                                             type.ToString() + " (" + RangeOf(type) + ")");
}

Status NotANumber(std::string_view text)
{
    return Status(ErrorCode::kDataError, TextForMessage(text) + " isn't a number");
}

LogicalType IntegerType(TypeId id) noexcept
{
    switch (id)
    {
    case TypeId::kSmallInt:
        return LogicalType::SmallInt();
    case TypeId::kInteger:
        return LogicalType::Integer();
    default:
        assert(id == TypeId::kBigInt);
        return LogicalType::BigInt();
    }
}

bool FitsDecimal(std::int64_t unscaled, int precision) noexcept
{
    const std::int64_t limit = PowerOfTen(precision);
    return unscaled > -limit && unscaled < limit;
}

// unscaled / 10^digits, rounded half away from zero.
std::int64_t DivideRounding(std::int64_t unscaled, int digits) noexcept
{
    const std::int64_t divisor = PowerOfTen(digits);
    std::int64_t quotient = unscaled / divisor;
    const std::int64_t remainder = unscaled % divisor;
    if (remainder >= (divisor + 1) / 2)
    {
        ++quotient;
    }
    else if (remainder <= -((divisor + 1) / 2))
    {
        --quotient;
    }
    return quotient;
}

// The shortest digits that read back as `value`, in plain notation when the decimal exponent is
// from -4 to 15 (with ".0" on whole numbers, so a DOUBLE never looks like an integer) and in
// exponent notation beyond: 1000000.0, 0.0025, 1e+16, 1e-05. Python's repr() draws the same lines.
template <typename Number>
std::string ShortestText(Number value)
{
    if (value == 0)
    {
        return "0.0"; // negative zero too
    }
    char text[64];
    const auto [end, error] =
        std::to_chars(text, text + sizeof(text), value, std::chars_format::scientific);
    assert(error == std::errc());
    const std::string_view scientific(text, static_cast<std::size_t>(end - text));
    const std::size_t e = scientific.find('e');
    int exponent = 0;
    std::from_chars(scientific.data() + e + (scientific[e + 1] == '+' ? 2 : 1),
                    scientific.data() + scientific.size(), exponent);
    if (exponent < -4 || exponent >= 16)
    {
        return std::string(scientific);
    }
    const bool negative = scientific.front() == '-';
    std::string digits;
    for (const char c : scientific.substr(negative ? 1 : 0, e - (negative ? 1 : 0)))
    {
        if (c != '.')
        {
            digits += c;
        }
    }
    std::string plain;
    if (exponent >= 0)
    {
        const auto whole = static_cast<std::size_t>(exponent) + 1;
        plain = digits.size() <= whole ? digits + std::string(whole - digits.size(), '0') + ".0"
                                       : digits.substr(0, whole) + "." + digits.substr(whole);
    }
    else
    {
        plain = "0." + std::string(static_cast<std::size_t>(-exponent - 1), '0') + digits;
    }
    return negative ? "-" + plain : plain;
}

} // namespace

Status OutOfRangeError(std::string_view what, const LogicalType &type)
{
    return OutOfRange(what, type);
}

std::int64_t PowerOfTen(int n) noexcept
{
    assert(n >= 0 && n <= 18);
    return kPowersOfTen[n];
}

std::int64_t MinOf(TypeId integer_type) noexcept
{
    switch (integer_type)
    {
    case TypeId::kSmallInt:
        return std::numeric_limits<std::int16_t>::min();
    case TypeId::kInteger:
        return std::numeric_limits<std::int32_t>::min();
    default:
        assert(integer_type == TypeId::kBigInt);
        return std::numeric_limits<std::int64_t>::min();
    }
}

std::int64_t MaxOf(TypeId integer_type) noexcept
{
    switch (integer_type)
    {
    case TypeId::kSmallInt:
        return std::numeric_limits<std::int16_t>::max();
    case TypeId::kInteger:
        return std::numeric_limits<std::int32_t>::max();
    default:
        assert(integer_type == TypeId::kBigInt);
        return std::numeric_limits<std::int64_t>::max();
    }
}

Result<Value> NumericLiteral(std::string_view text, bool negative)
{
    std::optional<ExactNumber> number = ScanNumber(text, false);
    if (!number)
    {
        return Status(ErrorCode::kSyntaxError, "`" + std::string(text) + "` isn't a number");
    }
    number->negative = negative;
    const std::string written = "`" + std::string(negative ? "-" : "") + std::string(text) + "`";
    if (!number->has_point && !number->has_exponent)
    {
        const std::optional<std::int64_t> value = ScaledInteger(*number, 0);
        if (!value)
        {
            return OutOfRange(written, LogicalType::BigInt());
        }
        return Value::BigInt(*value);
    }
    if (!number->has_exponent)
    {
        // Digits before the point, leading zeros aside, and those after it.
        const int scale = number->fraction_digits;
        const std::int64_t integer_digits =
            std::max<std::int64_t>(0, static_cast<std::int64_t>(number->digits.size()) - scale);
        const std::int64_t precision = std::max<std::int64_t>(1, integer_digits + scale);
        if (precision <= kMaxDecimalPrecision)
        {
            const std::optional<std::int64_t> unscaled = ScaledInteger(*number, scale);
            assert(unscaled.has_value());
            return Value::Decimal(*unscaled,
                                  LogicalType::Decimal(static_cast<int>(precision), scale));
        }
    }
    const double value = NearestFloat(*number, TypeId::kDouble);
    if (!std::isfinite(value))
    {
        return OutOfRange(written, LogicalType::Double());
    }
    return Value::Double(value);
}

Result<std::int64_t> TextToInteger(std::string_view text, TypeId integer_type)
{
    const std::optional<ExactNumber> number = ScanNumber(text, true);
    if (!number)
    {
        return NotANumber(text);
    }
    const std::optional<std::int64_t> value = ScaledInteger(*number, 0);
    if (!value || *value < MinOf(integer_type) || *value > MaxOf(integer_type))
    {
        return OutOfRange(TextForMessage(text), IntegerType(integer_type));
    }
    return *value;
}

Result<std::int64_t> TextToDecimal(std::string_view text, LogicalType decimal_type)
{
    const std::optional<ExactNumber> number = ScanNumber(text, true);
    if (!number)
    {
        return NotANumber(text);
    }
    const std::optional<std::int64_t> value = ScaledInteger(*number, decimal_type.Scale());
    if (!value || !FitsDecimal(*value, decimal_type.Precision()))
    {
        return OutOfRange(TextForMessage(text), decimal_type);
    }
    return *value;
}

Result<Int128> TextToWideDecimal(std::string_view text, LogicalType decimal_type)
{
    const std::optional<ExactNumber> number = ScanNumber(text, true);
    if (!number)
    {
        return NotANumber(text);
    }
    if (number->digits.empty())
    {
        return Int128(0);
    }
    // The digits kept at the type's scale, then whether the first one dropped rounds them up.
    const std::int64_t shift = number->exponent + decimal_type.Scale();
    const auto length = static_cast<std::int64_t>(number->digits.size());
    const std::int64_t kept = std::min(length, length + shift);
    if (kept + std::max<std::int64_t>(shift, 0) > decimal_type.Precision() + 1)
    {
        return OutOfRange(TextForMessage(text), decimal_type);
    }
    Int128 value;
    bool fits = true;
    for (std::int64_t i = 0; i < kept; ++i)
    {
        fits = fits && Int128::Multiply(value, 10, value) &&
               Int128::Add(value, number->digits[static_cast<std::size_t>(i)] - '0', value);
    }
    for (std::int64_t i = 0; i < shift; ++i)
    {
        fits = fits && Int128::Multiply(value, 10, value);
    }
    if (kept >= 0 && kept < length && number->digits[static_cast<std::size_t>(kept)] >= '5')
    {
        fits = fits && Int128::Add(value, 1, value);
    }
    if (!fits || !value.HasAtMostDigits(decimal_type.Precision()))
    {
        return OutOfRange(TextForMessage(text), decimal_type);
    }
    if (number->negative)
    {
        Int128::Subtract(0, value, value);
    }
    return value;
}

Result<Int128> RescaleDecimal(Int128 unscaled, int scale, LogicalType target)
{
    Int128 value = unscaled;
    bool fits = true;
    if (target.Scale() > scale)
    {
        fits = Int128::Multiply(value, Int128::PowerOfTen(target.Scale() - scale), value);
    }
    else if (target.Scale() < scale)
    {
        fits = Int128::DivideRounded(value, Int128::PowerOfTen(scale - target.Scale()), value);
    }
    if (!fits || !value.HasAtMostDigits(target.Precision()))
    {
        return OutOfRange(unscaled.ToString(scale), target);
    }
    return value;
}

Result<std::int64_t> WideDecimalToInteger(Int128 unscaled, int scale, TypeId target)
{
    Int128 value = unscaled;
    if (scale > 0)
    {
        Int128::DivideRounded(value, Int128::PowerOfTen(scale), value);
    }
    if (!value.FitsIn64Bits() || value.ToInt64() < MinOf(target) || value.ToInt64() > MaxOf(target))
    {
        return OutOfRange(unscaled.ToString(scale), IntegerType(target));
    }
    return value.ToInt64();
}

Result<double> TextToFloat(std::string_view text, TypeId float_type)
{
    const std::optional<ExactNumber> number = ScanNumber(text, true);
    if (!number)
    {
        return NotANumber(text);
    }
    const double value = NearestFloat(*number, float_type);
    if (!std::isfinite(value))
    {
        return OutOfRange(TextForMessage(text), float_type == TypeId::kReal
                                                    ? LogicalType::Real()
                                                    : LogicalType::Double());
    }
    return value;
}

Result<std::int64_t> IntegerToInteger(std::int64_t value, TypeId target)
{
    if (value < MinOf(target) || value > MaxOf(target))
    {
        return OutOfRange(std::to_string(value), IntegerType(target));
    }
    return value;
}

Result<std::int64_t> DecimalToInteger(std::int64_t unscaled, int scale, TypeId target)
{
    const std::int64_t value = DivideRounding(unscaled, scale);
    if (value < MinOf(target) || value > MaxOf(target))
    {
        return OutOfRange(FormatDecimal(unscaled, scale), IntegerType(target));
    }
    return value;
}

Result<std::int64_t> FloatToInteger(double value, TypeId target)
{
    const double rounded = std::round(value); // halfway cases away from zero
    // Compared as doubles: MaxOf(kBigInt) + 1 = 2^63 is exact as a double, MaxOf(kBigInt) isn't.
    const double low = static_cast<double>(MinOf(target));
    const double high = static_cast<double>(MaxOf(target) / 2 + 1) * 2; // MaxOf + 1
    if (!(rounded >= low && rounded < high))
    {
        return OutOfRange(FormatDouble(value), IntegerType(target));
    }
    return static_cast<std::int64_t>(rounded);
}

Result<std::int64_t> IntegerToDecimal(std::int64_t value, LogicalType target)
{
    std::int64_t unscaled = 0;
    if (!CheckedMultiply(value, PowerOfTen(target.Scale()), unscaled) ||
        !FitsDecimal(unscaled, target.Precision()))
    {
        return OutOfRange(std::to_string(value), target);
    }
    return unscaled;
}

Result<std::int64_t> DecimalToDecimal(std::int64_t unscaled, int scale, LogicalType target)
{
    std::int64_t result = 0;
    const bool fits = target.Scale() >= scale
                          ? CheckedMultiply(unscaled, PowerOfTen(target.Scale() - scale), result)
                          : (result = DivideRounding(unscaled, scale - target.Scale()), true);
    if (!fits || !FitsDecimal(result, target.Precision()))
    {
        return OutOfRange(FormatDecimal(unscaled, scale), target);
    }
    return result;
}

Result<std::int64_t> FloatToDecimal(double value, LogicalType target)
{
    const std::optional<ExactNumber> number = ScanNumber(FormatDouble(value), true);
    assert(number.has_value());
    const std::optional<std::int64_t> unscaled = ScaledInteger(*number, target.Scale());
    if (!unscaled || !FitsDecimal(*unscaled, target.Precision()))
    {
        return OutOfRange(FormatDouble(value), target);
    }
    return *unscaled;
}

double DecimalToFloat(std::int64_t unscaled, int scale) noexcept
{
    return static_cast<double>(unscaled) / static_cast<double>(PowerOfTen(scale));
}

bool DivideDecimal(std::int64_t a, int a_scale, std::int64_t b, int b_scale,
                   const LogicalType &result, std::int64_t &quotient) noexcept
{
    const auto magnitude = [](std::int64_t value)
    {
        return value < 0 ? 0 - static_cast<std::uint64_t>(value)
                         : static_cast<std::uint64_t>(value);
    };
    // The result's unscaled number is |a| × 10^digits / |b|: the whole part, then one digit at a
    // time, then one more to round with.
    const int digits = result.Scale() - a_scale + b_scale;
    const auto limit = static_cast<std::uint64_t>(PowerOfTen(result.Precision()));
    const std::uint64_t divisor = magnitude(b);
    std::uint64_t value = magnitude(a) / divisor;
    std::uint64_t remainder = magnitude(a) % divisor;
    for (int i = 0; i < digits; ++i)
    {
        if (value >= limit) // it only grows from here
        {
            return false;
        }
        value = value * 10 + remainder * 10 / divisor;
        remainder = remainder * 10 % divisor;
    }
    if (digits >= 0 && remainder * 10 / divisor >= 5)
    {
        ++value;
    }
    if (value >= limit)
    {
        return false;
    }
    const auto signed_value = static_cast<std::int64_t>(value);
    quotient = (a < 0) != (b < 0) ? -signed_value : signed_value;
    return true;
}

Result<double> FloatToReal(double value)
{
    // Values below 2^128 - 2^103 round to at most the largest float; from there on, to infinity.
    const double limit = std::ldexp(1.0, 128) - std::ldexp(1.0, 103);
    if (!(std::fabs(value) < limit))
    {
        return OutOfRange(FormatDouble(value), LogicalType::Real());
    }
    const double magnitude =
        std::min(std::fabs(value), static_cast<double>(std::numeric_limits<float>::max()));
    const auto result = static_cast<double>(static_cast<float>(std::copysign(magnitude, value)));
    return result == 0 ? 0.0 : result; // no negative zero
}

Result<double> PowerOf(double base, double exponent)
{
    if (base == 0 && exponent < 0)
    {
        return Status(ErrorCode::kDataError, "0 ** " + FormatDouble(exponent) + " divides by zero");
    }
    const double result = std::pow(base, exponent);
    if (std::isnan(result))
    {
        return Status(ErrorCode::kDataError,
                      FormatDouble(base) + " ** " + FormatDouble(exponent) + " has no real value");
    }
    if (!std::isfinite(result))
    {
        return OutOfRange(FormatDouble(base) + " ** " + FormatDouble(exponent),
                          LogicalType::Double());
    }
    return result == 0 ? 0.0 : result;
}

Result<double> RoundFloat(double value, std::int64_t digits)
{
    if (digits < -400)
    {
        return 0.0; // every double is below 10^400
    }
    std::optional<ExactNumber> number = ScanNumber(FormatDouble(value), true);
    assert(number.has_value());
    // The value is digits × 10^exponent; keep the digits at or above 10^-digits.
    const auto length = static_cast<std::int64_t>(number->digits.size());
    if (number->digits.empty() || digits > 400 || number->exponent >= -digits)
    {
        return value;
    }
    const std::int64_t kept = length + number->exponent + digits;
    std::string rounded = kept > 0 ? number->digits.substr(0, static_cast<std::size_t>(kept)) : "";
    const bool up = kept >= 0 && number->digits[static_cast<std::size_t>(kept)] >= '5';
    if (up)
    {
        // Add one to the kept digits, carrying left.
        std::size_t i = rounded.size();
        for (; i > 0 && rounded[i - 1] == '9'; --i)
        {
            rounded[i - 1] = '0';
        }
        if (i == 0)
        {
            rounded.insert(rounded.begin(), '1');
        }
        else
        {
            ++rounded[i - 1];
        }
    }
    if (rounded.empty())
    {
        return 0.0;
    }
    const std::string text =
        std::string(number->negative ? "-" : "") + rounded + "e" + std::to_string(-digits);
    const double result = ParseFloatText(text);
    if (!std::isfinite(result))
    {
        return OutOfRange("round(" + FormatDouble(value) + ", " + std::to_string(digits) + ")",
                          LogicalType::Double());
    }
    return result == 0 ? 0.0 : result;
}

std::string FormatDecimal(std::int64_t unscaled, int scale)
{
    // Work with the magnitude as unsigned, so the most negative number has one too.
    const bool negative = unscaled < 0;
    const std::uint64_t magnitude =
        negative ? ~static_cast<std::uint64_t>(unscaled) + 1 : static_cast<std::uint64_t>(unscaled);
    std::string digits = std::to_string(magnitude);
    const auto scale_digits = static_cast<std::size_t>(scale);
    if (digits.size() <= scale_digits)
    {
        digits.insert(0, scale_digits + 1 - digits.size(), '0');
    }
    if (scale_digits > 0)
    {
        digits.insert(digits.size() - scale_digits, 1, '.');
    }
    return negative ? "-" + digits : digits;
}

std::string FormatDouble(double value)
{
    return ShortestText(value);
}

std::string FormatReal(float value)
{
    return ShortestText(value);
}

} // namespace mapsql
