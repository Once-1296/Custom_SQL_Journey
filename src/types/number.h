#pragma once

// Numbers: reading them from text, writing them as text, and converting between the numeric types,
// as docs/reference/types.md defines. Integer types (SMALLINT, INTEGER, BIGINT) and DECIMAL travel
// as std::int64_t (a DECIMAL as its unscaled number: 12.34 at scale 2 is 1234), REAL and DOUBLE as
// double.
//
// Every function that can fail returns kDataError with a message that names the value and the
// type, e.g. "40000 is out of range for SMALLINT (-32768 to 32767)".

#include "common/status.h"
#include "types/type.h"
#include "types/value.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace mapsql
{

// 10^n, for 0 <= n <= 18.
std::int64_t PowerOfTen(int n) noexcept;

// kDataError "<what> is out of range for <type> (<its range>)", e.g. "40000 is out of range for
// SMALLINT (-32768 to 32767)", for a numeric type.
Status OutOfRangeError(std::string_view what, const LogicalType &type);

// The range of an integer type: SMALLINT, INTEGER or BIGINT.
std::int64_t MinOf(TypeId integer_type) noexcept;
std::int64_t MaxOf(TypeId integer_type) noexcept;

// ----- Reading numbers ------------------------------------------------------------------------

// The value of a numeric literal token, typed as the Literal types table says:
// - an integer (42, 0xFF, 1_000) is BIGINT;
// - a decimal without an exponent (3.14) is DECIMAL(p, s), where s is the number of digits after
//   the point and p counts those and the digits before the point except leading zeros (0.05 is
//   DECIMAL(2, 2)); it is DOUBLE instead when p would be more than 18;
// - a decimal with an exponent (1e6) is DOUBLE.
// `negative` applies a minus sign written just before the literal, which is how
// -9223372036854775808 fits in a BIGINT. kDataError if the number doesn't fit its type.
Result<Value> NumericLiteral(std::string_view text, bool negative = false);

// CAST(text AS type) for the numeric types. The text must be a number in literal syntax, without
// underscores but with an optional sign, and may be surrounded by whitespace: ' -12.5 ', '0xFF',
// '1e3'. It is then converted as the number-to-number conversions below convert, rounding where
// they round.
Result<std::int64_t> TextToInteger(std::string_view text, TypeId integer_type);
Result<std::int64_t> TextToDecimal(std::string_view text, LogicalType decimal_type);
// The same for a wide DECIMAL (more than 18 digits), as Int128.
Result<Int128> TextToWideDecimal(std::string_view text, LogicalType decimal_type);
// `float_type` is REAL (the result is rounded to REAL's precision) or DOUBLE.
Result<double> TextToFloat(std::string_view text, TypeId float_type);

// ----- Converting between numeric types -------------------------------------------------------

// Converting to an integer, or to a DECIMAL with fewer digits after the point, rounds half away
// from zero (2.5 becomes 3, -2.5 becomes -3). A result outside the target's range is kDataError.
Result<std::int64_t> IntegerToInteger(std::int64_t value, TypeId target);
Result<std::int64_t> DecimalToInteger(std::int64_t unscaled, int scale, TypeId target);
Result<std::int64_t> FloatToInteger(double value, TypeId target);
Result<std::int64_t> IntegerToDecimal(std::int64_t value, LogicalType target);
Result<std::int64_t> DecimalToDecimal(std::int64_t unscaled, int scale, LogicalType target);
// Converts the number the double's shortest text names, so 1.005 becomes 1.01 at scale 2 even
// though the nearest double is slightly below 1.005.
Result<std::int64_t> FloatToDecimal(double value, LogicalType target);
double DecimalToFloat(std::int64_t unscaled, int scale) noexcept;
// For DECIMALs of any width: `unscaled` at `scale` as `target`, a DECIMAL (rounding half away
// from zero to a smaller scale), or an integer type.
Result<Int128> RescaleDecimal(Int128 unscaled, int scale, LogicalType target);
Result<std::int64_t> WideDecimalToInteger(Int128 unscaled, int scale, TypeId target);

// a / b for unscaled DECIMALs of the given scales (b not 0), rounded half away from zero to the
// scale of `result`. Returns false if the quotient doesn't fit `result`'s precision. The
// remainder stays below |b| < 10^18, so long division needs only 64 bits.
bool DivideDecimal(std::int64_t a, int a_scale, std::int64_t b, int b_scale,
                   const LogicalType &result, std::int64_t &quotient) noexcept;
// Rounds to REAL's precision. kDataError beyond REAL's range.
Result<double> FloatToReal(double value);

// ----- Arithmetic on floats ------------------------------------------------------------------

// base ** exponent as DOUBLE: kDataError when the result isn't a finite real number, such as
// 0 ** -1 or (-8) ** 0.5.
Result<double> PowerOf(double base, double exponent);

// round(value, digits) for DOUBLE: rounds the number the double's shortest text names (so 2.675
// rounds up to 2.68), half away from zero, keeping `digits` digits after the point (or rounding to
// tens, hundreds, ... for negative `digits`).
Result<double> RoundFloat(double value, std::int64_t digits);

// ----- Writing numbers ------------------------------------------------------------------------

// A DECIMAL with exactly `scale` digits after the point: FormatDecimal(-5, 2) is "-0.05".
std::string FormatDecimal(std::int64_t unscaled, int scale);
// The shortest text that reads back as the same value: "0.1", "1e+300".
std::string FormatDouble(double value);
std::string FormatReal(float value);

} // namespace mapsql
