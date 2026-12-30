#include "execution/functions.h"

#include "binder/type_rules.h"
#include "common/checked_math.h"
#include "common/utf8.h"
#include "execution/cast.h"
#include "types/number.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

namespace mapsql
{
namespace
{

// ----- Binding --------------------------------------------------------------------------------

Status WrongCount(std::string_view name, std::string_view expected, std::size_t got)
{
    return Status(ErrorCode::kTypeError, "`" + std::string(name) + "` takes " +
                                             std::string(expected) + ", not " +
                                             std::to_string(got));
}

Status Needs(std::string_view name, std::string_view what, const LogicalType &got)
{
    return Status(ErrorCode::kTypeError, "`" + std::string(name) + "` needs " + std::string(what) +
                                             ", not " + got.ToString());
}

// An untyped NULL argument stands for any type; this picks `fallback` for it.
LogicalType OrNull(const LogicalType &type, const LogicalType &fallback)
{
    return IsNull(type) ? fallback : type;
}

Result<LogicalType> NumberArgument(std::string_view name, const LogicalType &type)
{
    const LogicalType resolved = OrNull(type, LogicalType::BigInt());
    if (!IsNumeric(resolved))
    {
        return Needs(name, "a number", type);
    }
    return resolved;
}

Result<LogicalType> TextArgument(std::string_view name, const LogicalType &type)
{
    const LogicalType resolved = OrNull(type, LogicalType::Text());
    if (!resolved.IsText())
    {
        return Needs(name, "TEXT", type);
    }
    return LogicalType::Text();
}

Result<LogicalType> IntegerArgument(std::string_view name, const LogicalType &type)
{
    const LogicalType resolved = OrNull(type, LogicalType::BigInt());
    if (!resolved.IsInteger())
    {
        return Needs(name, "an integer", type);
    }
    return LogicalType::BigInt();
}

Result<FunctionSignature> BindSameNumber(std::string_view name,
                                         std::span<const LogicalType> arguments)
{
    if (arguments.size() != 1)
    {
        return WrongCount(name, "1 argument", arguments.size());
    }
    MAPSQL_ASSIGN_OR_RETURN(const LogicalType type, NumberArgument(name, arguments[0]));
    return FunctionSignature{{type}, type};
}

Result<FunctionSignature> BindAbs(std::span<const LogicalType> arguments, std::span<const Value>)
{
    return BindSameNumber("abs", arguments);
}

Result<FunctionSignature> BindRounding(std::string_view name,
                                       std::span<const LogicalType> arguments)
{
    if (arguments.size() != 1)
    {
        return WrongCount(name, "1 argument", arguments.size());
    }
    MAPSQL_ASSIGN_OR_RETURN(const LogicalType type, NumberArgument(name, arguments[0]));
    if (type.Id() == TypeId::kDecimal)
    {
        return FunctionSignature{
            {type},
            LogicalType::Decimal(
                std::min(kMaxDecimalPrecision, type.Precision() - type.Scale() + 1), 0)};
    }
    return FunctionSignature{{type}, type};
}

Result<FunctionSignature> BindCeil(std::span<const LogicalType> arguments, std::span<const Value>)
{
    return BindRounding("ceil", arguments);
}

Result<FunctionSignature> BindFloor(std::span<const LogicalType> arguments, std::span<const Value>)
{
    return BindRounding("floor", arguments);
}

Result<FunctionSignature> BindRound(std::span<const LogicalType> arguments,
                                    std::span<const Value> constants)
{
    if (arguments.empty() || arguments.size() > 2)
    {
        return WrongCount("round", "1 or 2 arguments", arguments.size());
    }
    MAPSQL_ASSIGN_OR_RETURN(const LogicalType type, NumberArgument("round", arguments[0]));
    std::int64_t digits = 0;
    if (arguments.size() == 2)
    {
        MAPSQL_RETURN_IF_ERROR(IntegerArgument("round", arguments[1]).GetStatus());
        if (constants[1].IsNull() && !IsNull(constants[1].Type()))
        {
            return Status(ErrorCode::kTypeError,
                          "the digits `round` rounds to must be a constant integer");
        }
        digits = constants[1].IsNull() ? 0 : constants[1].GetInteger();
    }
    std::vector<LogicalType> parameters = {type};
    if (arguments.size() == 2)
    {
        parameters.push_back(LogicalType::BigInt());
    }
    if (type.Id() == TypeId::kDecimal && digits < type.Scale())
    {
        const int scale = static_cast<int>(std::max<std::int64_t>(digits, 0));
        return FunctionSignature{
            parameters, LogicalType::Decimal(std::min(kMaxDecimalPrecision,
                                                      type.Precision() - type.Scale() + scale + 1),
                                             scale)};
    }
    return FunctionSignature{parameters, type};
}

Result<FunctionSignature> BindFloatFunction(std::string_view name, std::size_t count,
                                            std::span<const LogicalType> arguments)
{
    if (arguments.size() != count)
    {
        return WrongCount(name, count == 1 ? "1 argument" : "2 arguments", arguments.size());
    }
    for (const LogicalType &argument : arguments)
    {
        MAPSQL_RETURN_IF_ERROR(NumberArgument(name, argument).GetStatus());
    }
    return FunctionSignature{std::vector<LogicalType>(count, LogicalType::Double()),
                             LogicalType::Double()};
}

Result<FunctionSignature> BindSqrt(std::span<const LogicalType> arguments, std::span<const Value>)
{
    return BindFloatFunction("sqrt", 1, arguments);
}

Result<FunctionSignature> BindPower(std::span<const LogicalType> arguments, std::span<const Value>)
{
    return BindFloatFunction("power", 2, arguments);
}

Result<FunctionSignature> BindMod(std::span<const LogicalType> arguments, std::span<const Value>)
{
    if (arguments.size() != 2)
    {
        return WrongCount("mod", "2 arguments", arguments.size());
    }
    for (const LogicalType &argument : arguments)
    {
        MAPSQL_RETURN_IF_ERROR(IntegerArgument("mod", argument).GetStatus());
    }
    MAPSQL_ASSIGN_OR_RETURN(const OperatorTypes types,
                            ArithmeticTypes(BinaryOp::kModulo, arguments[0], arguments[1]));
    return FunctionSignature{{types.left, types.right}, types.result};
}

Result<FunctionSignature> BindLength(std::span<const LogicalType> arguments, std::span<const Value>)
{
    if (arguments.size() != 1)
    {
        return WrongCount("length", "1 argument", arguments.size());
    }
    const LogicalType type = OrNull(arguments[0], LogicalType::Text());
    if (!type.IsText() && type.Id() != TypeId::kBlob)
    {
        return Needs("length", "TEXT or a BLOB", arguments[0]);
    }
    return FunctionSignature{{type.IsText() ? LogicalType::Text() : type}, LogicalType::BigInt()};
}

Result<FunctionSignature> BindCharLength(std::span<const LogicalType> arguments,
                                         std::span<const Value>)
{
    if (arguments.size() != 1)
    {
        return WrongCount("char_length", "1 argument", arguments.size());
    }
    MAPSQL_ASSIGN_OR_RETURN(const LogicalType type, TextArgument("char_length", arguments[0]));
    return FunctionSignature{{type}, LogicalType::BigInt()};
}

Result<FunctionSignature> BindOctetLength(std::span<const LogicalType> arguments,
                                          std::span<const Value> constants)
{
    if (arguments.size() != 1)
    {
        return WrongCount("octet_length", "1 argument", arguments.size());
    }
    if (const LogicalType type = OrNull(arguments[0], LogicalType::Text());
        !type.IsText() && type.Id() != TypeId::kBlob)
    {
        return Needs("octet_length", "TEXT or a BLOB", arguments[0]);
    }
    return BindLength(arguments, constants);
}

Result<FunctionSignature> BindText(std::string_view name, std::span<const LogicalType> arguments)
{
    if (arguments.size() != 1)
    {
        return WrongCount(name, "1 argument", arguments.size());
    }
    MAPSQL_ASSIGN_OR_RETURN(const LogicalType type, TextArgument(name, arguments[0]));
    return FunctionSignature{{type}, LogicalType::Text()};
}

Result<FunctionSignature> BindLower(std::span<const LogicalType> arguments, std::span<const Value>)
{
    return BindText("lower", arguments);
}

Result<FunctionSignature> BindUpper(std::span<const LogicalType> arguments, std::span<const Value>)
{
    return BindText("upper", arguments);
}

Result<FunctionSignature> BindSubstr(std::span<const LogicalType> arguments, std::span<const Value>)
{
    if (arguments.size() < 2 || arguments.size() > 3)
    {
        return WrongCount("substr", "2 or 3 arguments", arguments.size());
    }
    const LogicalType type = OrNull(arguments[0], LogicalType::Text());
    if (!type.IsText() && type.Id() != TypeId::kBlob)
    {
        return Needs("substr", "TEXT or a BLOB", arguments[0]);
    }
    const LogicalType result = type.IsText() ? LogicalType::Text() : LogicalType::Blob();
    std::vector<LogicalType> parameters = {result};
    for (std::size_t i = 1; i < arguments.size(); ++i)
    {
        MAPSQL_ASSIGN_OR_RETURN(LogicalType integer, IntegerArgument("substr", arguments[i]));
        parameters.push_back(integer);
    }
    return FunctionSignature{parameters, result};
}

Result<FunctionSignature> BindTrimming(std::string_view name,
                                       std::span<const LogicalType> arguments)
{
    if (arguments.empty() || arguments.size() > 2)
    {
        return WrongCount(name, "1 or 2 arguments", arguments.size());
    }
    std::vector<LogicalType> parameters;
    for (const LogicalType &argument : arguments)
    {
        MAPSQL_ASSIGN_OR_RETURN(LogicalType text, TextArgument(name, argument));
        parameters.push_back(text);
    }
    return FunctionSignature{parameters, LogicalType::Text()};
}

Result<FunctionSignature> BindTrim(std::span<const LogicalType> arguments, std::span<const Value>)
{
    return BindTrimming("trim", arguments);
}

Result<FunctionSignature> BindLtrim(std::span<const LogicalType> arguments, std::span<const Value>)
{
    return BindTrimming("ltrim", arguments);
}

Result<FunctionSignature> BindRtrim(std::span<const LogicalType> arguments, std::span<const Value>)
{
    return BindTrimming("rtrim", arguments);
}

Result<FunctionSignature> BindReplace(std::span<const LogicalType> arguments,
                                      std::span<const Value>)
{
    if (arguments.size() != 3)
    {
        return WrongCount("replace", "3 arguments", arguments.size());
    }
    for (const LogicalType &argument : arguments)
    {
        MAPSQL_RETURN_IF_ERROR(TextArgument("replace", argument).GetStatus());
    }
    return FunctionSignature{{LogicalType::Text(), LogicalType::Text(), LogicalType::Text()},
                             LogicalType::Text()};
}

Result<FunctionSignature> BindInstr(std::span<const LogicalType> arguments, std::span<const Value>)
{
    if (arguments.size() != 2)
    {
        return WrongCount("instr", "2 arguments", arguments.size());
    }
    for (const LogicalType &argument : arguments)
    {
        MAPSQL_RETURN_IF_ERROR(TextArgument("instr", argument).GetStatus());
    }
    return FunctionSignature{{LogicalType::Text(), LogicalType::Text()}, LogicalType::BigInt()};
}

// ----- Kernels --------------------------------------------------------------------------------

using Arguments = std::span<const Vector *const>;

Status AbsKernel(Arguments arguments, const Selection &rows, Vector &result)
{
    const Vector &input = *arguments[0];
    const LogicalType &type = result.Type();
    Status status;
    rows.ForEach(
        [&](std::size_t row)
        {
            if (result.Physical() == PhysicalType::kFloat)
            {
                result.SetFloat(row, std::fabs(input.GetFloat(row)));
                return;
            }
            const std::int64_t value = input.GetInteger(row);
            if (type.IsInteger() && value == MinOf(type.Id()))
            {
                status = OutOfRangeError("abs(" + std::to_string(value) + ")", type);
                return;
            }
            result.SetInteger(row, value < 0 ? -value : value);
        });
    return status;
}

// Rounds an unscaled DECIMAL to a whole number: up (ceil) or down (floor).
std::int64_t RoundDecimalToWhole(std::int64_t unscaled, int scale, bool up) noexcept
{
    const std::int64_t divisor = PowerOfTen(scale);
    std::int64_t quotient = unscaled / divisor;
    const std::int64_t remainder = unscaled % divisor;
    if (up && remainder > 0)
    {
        ++quotient;
    }
    if (!up && remainder < 0)
    {
        --quotient;
    }
    return quotient;
}

Status CeilOrFloor(Arguments arguments, const Selection &rows, Vector &result, bool up)
{
    const Vector &input = *arguments[0];
    const LogicalType &type = input.Type();
    rows.ForEach(
        [&](std::size_t row)
        {
            if (result.Physical() == PhysicalType::kFloat)
            {
                const double value =
                    up ? std::ceil(input.GetFloat(row)) : std::floor(input.GetFloat(row));
                result.SetFloat(row, value == 0 ? 0.0 : value);
            }
            else if (type.Id() == TypeId::kDecimal)
            {
                result.SetInteger(row,
                                  RoundDecimalToWhole(input.GetInteger(row), type.Scale(), up));
            }
            else
            {
                result.SetInteger(row, input.GetInteger(row));
            }
        });
    return Status::Ok();
}

Status CeilKernel(Arguments arguments, const Selection &rows, Vector &result)
{
    return CeilOrFloor(arguments, rows, result, true);
}

Status FloorKernel(Arguments arguments, const Selection &rows, Vector &result)
{
    return CeilOrFloor(arguments, rows, result, false);
}

// value / 10^digits, rounded half away from zero (digits may exceed 18: the result is then 0).
std::int64_t DivideByPowerOfTen(std::int64_t value, std::int64_t digits) noexcept
{
    if (digits > 18)
    {
        return 0;
    }
    const std::int64_t divisor = PowerOfTen(static_cast<int>(digits));
    std::int64_t quotient = value / divisor;
    const std::int64_t remainder = value % divisor;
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

Status RoundKernel(Arguments arguments, const Selection &rows, Vector &result)
{
    const Vector &input = *arguments[0];
    const LogicalType &type = input.Type();
    const LogicalType &result_type = result.Type();
    Status status;
    rows.ForEach(
        [&](std::size_t row)
        {
            if (!status.IsOk())
            {
                return;
            }
            // Below -40 every result is 0 anyway; clamping keeps the arithmetic in range.
            const std::int64_t digits = std::max<std::int64_t>(
                arguments.size() > 1 ? arguments[1]->GetInteger(row) : 0, -40);
            if (result.Physical() == PhysicalType::kFloat)
            {
                Result<double> rounded = RoundFloat(input.GetFloat(row), digits);
                if (rounded.IsOk() && result_type.Id() == TypeId::kReal)
                {
                    rounded = FloatToReal(*rounded);
                }
                status = rounded.GetStatus();
                if (status.IsOk())
                {
                    result.SetFloat(row, *rounded);
                }
                return;
            }
            const std::int64_t value = input.GetInteger(row);
            const int scale = type.Id() == TypeId::kDecimal ? type.Scale() : 0;
            if (digits >= scale)
            {
                result.SetInteger(row, value);
                return;
            }
            // Round away `scale - digits` digits, then put back the zeros of a negative `digits`.
            const std::int64_t whole = DivideByPowerOfTen(value, scale - digits);
            std::int64_t rounded = whole;
            if (digits < 0 &&
                (-digits > 18 ||
                 !CheckedMultiply(whole, PowerOfTen(static_cast<int>(-digits)), rounded)))
            {
                rounded = whole == 0 ? 0 : std::numeric_limits<std::int64_t>::max();
            }
            const bool fits =
                result_type.Id() == TypeId::kDecimal
                    ? rounded > -PowerOfTen(result_type.Precision()) &&
                          rounded < PowerOfTen(result_type.Precision())
                    : rounded >= MinOf(result_type.Id()) && rounded <= MaxOf(result_type.Id());
            if (!fits || rounded == std::numeric_limits<std::int64_t>::max())
            {
                status =
                    OutOfRangeError("round(" +
                                        (type.Id() == TypeId::kDecimal ? FormatDecimal(value, scale)
                                                                       : std::to_string(value)) +
                                        ", " + std::to_string(digits) + ")",
                                    result_type);
                return;
            }
            result.SetInteger(row, rounded);
        });
    return status;
}

Status SqrtKernel(Arguments arguments, const Selection &rows, Vector &result)
{
    Status status;
    rows.ForEach(
        [&](std::size_t row)
        {
            const double value = arguments[0]->GetFloat(row);
            if (value < 0)
            {
                status = Status(ErrorCode::kDataError,
                                "sqrt(" + FormatDouble(value) + ") has no real value");
                return;
            }
            result.SetFloat(row, std::sqrt(value));
        });
    return status;
}

Status PowerKernel(Arguments arguments, const Selection &rows, Vector &result)
{
    Status status;
    rows.ForEach(
        [&](std::size_t row)
        {
            if (!status.IsOk())
            {
                return;
            }
            const Result<double> value =
                PowerOf(arguments[0]->GetFloat(row), arguments[1]->GetFloat(row));
            status = value.GetStatus();
            if (value.IsOk())
            {
                result.SetFloat(row, *value);
            }
        });
    return status;
}

Status ModKernel(Arguments arguments, const Selection &rows, Vector &result)
{
    Status status;
    rows.ForEach(
        [&](std::size_t row)
        {
            const std::int64_t divisor = arguments[1]->GetInteger(row);
            if (divisor == 0)
            {
                status = Status(ErrorCode::kDataError, "division by zero");
                return;
            }
            // -9223372036854775808 % -1 overflows in C++; the remainder is 0.
            result.SetInteger(row, divisor == -1 ? 0 : arguments[0]->GetInteger(row) % divisor);
        });
    return status;
}

Status LengthKernel(Arguments arguments, const Selection &rows, Vector &result)
{
    const Vector &input = *arguments[0];
    const bool text = input.Type().IsText();
    rows.ForEach(
        [&](std::size_t row)
        {
            const std::string &value = input.GetString(row);
            result.SetInteger(
                row, static_cast<std::int64_t>(text ? CountCharacters(value) : value.size()));
        });
    return Status::Ok();
}

Status OctetLengthKernel(Arguments arguments, const Selection &rows, Vector &result)
{
    rows.ForEach(
        [&](std::size_t row)
        {
            result.SetInteger(row, static_cast<std::int64_t>(arguments[0]->GetString(row).size()));
        });
    return Status::Ok();
}

Status ChangeCase(Arguments arguments, const Selection &rows, Vector &result, bool upper)
{
    rows.ForEach(
        [&](std::size_t row)
        {
            std::string text = arguments[0]->GetString(row);
            for (char &c : text)
            {
                if (upper && c >= 'a' && c <= 'z')
                {
                    c = static_cast<char>(c - 'a' + 'A');
                }
                else if (!upper && c >= 'A' && c <= 'Z')
                {
                    c = static_cast<char>(c - 'A' + 'a');
                }
            }
            result.SetString(row, std::move(text));
        });
    return Status::Ok();
}

Status LowerKernel(Arguments arguments, const Selection &rows, Vector &result)
{
    return ChangeCase(arguments, rows, result, false);
}

Status UpperKernel(Arguments arguments, const Selection &rows, Vector &result)
{
    return ChangeCase(arguments, rows, result, true);
}

// The byte offset of character `position` (from 0) of UTF-8 text, or the text's size.
std::size_t ByteOffset(std::string_view text, std::int64_t position) noexcept
{
    std::size_t offset = 0;
    for (std::int64_t i = 0; i < position && offset < text.size(); ++i)
    {
        offset += DecodeUtf8(text, offset).length;
    }
    return offset;
}

Status SubstrKernel(Arguments arguments, const Selection &rows, Vector &result)
{
    const bool text = arguments[0]->Type().IsText();
    Status status;
    rows.ForEach(
        [&](std::size_t row)
        {
            const std::string &value = arguments[0]->GetString(row);
            const std::int64_t start = arguments[1]->GetInteger(row);
            std::int64_t length = std::numeric_limits<std::int64_t>::max();
            if (arguments.size() > 2)
            {
                length = arguments[2]->GetInteger(row);
                if (length < 0)
                {
                    status =
                        Status(ErrorCode::kDataError, "`substr` can't take a negative length (" +
                                                          std::to_string(length) + ")");
                    return;
                }
            }
            // Positions start + 0 .. start + length - 1, counted from 1, within the value.
            const std::int64_t first = std::max<std::int64_t>(start, 1);
            // start + length, or "to the end" when that overflows (a negative start can't).
            std::int64_t end = std::numeric_limits<std::int64_t>::max();
            if (!CheckedAdd(start, length, end))
            {
                end = std::numeric_limits<std::int64_t>::max();
            }
            if (end <= first)
            {
                result.SetString(row, "");
                return;
            }
            if (!text)
            {
                const auto size = static_cast<std::int64_t>(value.size());
                const std::int64_t from = std::min(first - 1, size);
                const std::int64_t to = std::min(end - 1, size);
                result.SetString(row, value.substr(static_cast<std::size_t>(from),
                                                   static_cast<std::size_t>(to - from)));
                return;
            }
            const std::size_t from = ByteOffset(value, first - 1);
            const std::size_t to =
                from + ByteOffset(std::string_view(value).substr(from), end - first);
            result.SetString(row, value.substr(from, to - from));
        });
    return status;
}

// The characters of UTF-8 text, as code points.
std::vector<char32_t> CodePoints(std::string_view text)
{
    std::vector<char32_t> points;
    for (std::size_t i = 0; i < text.size();)
    {
        const Utf8Char c = DecodeUtf8(text, i);
        points.push_back(c.code_point);
        i += c.length;
    }
    return points;
}

Status Trim(Arguments arguments, const Selection &rows, Vector &result, bool left, bool right)
{
    rows.ForEach(
        [&](std::size_t row)
        {
            const std::string &value = arguments[0]->GetString(row);
            const std::vector<char32_t> remove = arguments.size() > 1
                                                     ? CodePoints(arguments[1]->GetString(row))
                                                     : std::vector<char32_t>{U' '};
            const auto removable = [&](char32_t c)
            { return std::find(remove.begin(), remove.end(), c) != remove.end(); };
            std::size_t begin = 0;
            std::size_t end = value.size();
            while (left && begin < end)
            {
                const Utf8Char c = DecodeUtf8(value, begin);
                if (!removable(c.code_point))
                {
                    break;
                }
                begin += c.length;
            }
            while (right && end > begin)
            {
                // Step back to the start of the last character.
                std::size_t start = end - 1;
                while (start > begin && (static_cast<unsigned char>(value[start]) & 0xC0) == 0x80)
                {
                    --start;
                }
                if (!removable(DecodeUtf8(value, start).code_point))
                {
                    break;
                }
                end = start;
            }
            result.SetString(row, value.substr(begin, end - begin));
        });
    return Status::Ok();
}

Status TrimKernel(Arguments arguments, const Selection &rows, Vector &result)
{
    return Trim(arguments, rows, result, true, true);
}

Status LtrimKernel(Arguments arguments, const Selection &rows, Vector &result)
{
    return Trim(arguments, rows, result, true, false);
}

Status RtrimKernel(Arguments arguments, const Selection &rows, Vector &result)
{
    return Trim(arguments, rows, result, false, true);
}

Status ReplaceKernel(Arguments arguments, const Selection &rows, Vector &result)
{
    rows.ForEach(
        [&](std::size_t row)
        {
            const std::string &value = arguments[0]->GetString(row);
            const std::string &from = arguments[1]->GetString(row);
            const std::string &to = arguments[2]->GetString(row);
            if (from.empty())
            {
                result.SetString(row, value);
                return;
            }
            std::string out;
            std::size_t start = 0;
            for (std::size_t found = value.find(from); found != std::string::npos;
                 found = value.find(from, start))
            {
                out.append(value, start, found - start);
                out += to;
                start = found + from.size();
            }
            out.append(value, start);
            result.SetString(row, std::move(out));
        });
    return Status::Ok();
}

Status InstrKernel(Arguments arguments, const Selection &rows, Vector &result)
{
    rows.ForEach(
        [&](std::size_t row)
        {
            const std::string &value = arguments[0]->GetString(row);
            const std::size_t found = value.find(arguments[1]->GetString(row));
            result.SetInteger(row, found == std::string::npos
                                       ? 0
                                       : static_cast<std::int64_t>(CountCharacters(
                                             std::string_view(value).substr(0, found))) +
                                             1);
        });
    return Status::Ok();
}

constexpr std::array kFunctions = {
    ScalarFunction{"abs", BindAbs, AbsKernel},
    ScalarFunction{"ceil", BindCeil, CeilKernel},
    ScalarFunction{"ceiling", BindCeil, CeilKernel},
    ScalarFunction{"char_length", BindCharLength, LengthKernel},
    ScalarFunction{"character_length", BindCharLength, LengthKernel},
    ScalarFunction{"floor", BindFloor, FloorKernel},
    ScalarFunction{"instr", BindInstr, InstrKernel},
    ScalarFunction{"length", BindLength, LengthKernel},
    ScalarFunction{"lower", BindLower, LowerKernel},
    ScalarFunction{"ltrim", BindLtrim, LtrimKernel},
    ScalarFunction{"mod", BindMod, ModKernel},
    ScalarFunction{"octet_length", BindOctetLength, OctetLengthKernel},
    ScalarFunction{"power", BindPower, PowerKernel},
    ScalarFunction{"replace", BindReplace, ReplaceKernel},
    ScalarFunction{"round", BindRound, RoundKernel},
    ScalarFunction{"rtrim", BindRtrim, RtrimKernel},
    ScalarFunction{"sqrt", BindSqrt, SqrtKernel},
    ScalarFunction{"substr", BindSubstr, SubstrKernel},
    ScalarFunction{"substring", BindSubstr, SubstrKernel},
    ScalarFunction{"trim", BindTrim, TrimKernel},
    ScalarFunction{"upper", BindUpper, UpperKernel},
};

} // namespace

const ScalarFunction *FindScalarFunction(std::string_view name) noexcept
{
    for (const ScalarFunction &function : kFunctions)
    {
        if (function.name == name)
        {
            return &function;
        }
    }
    return nullptr;
}

std::optional<AggregateKind> FindAggregate(std::string_view name) noexcept
{
    if (name == "count")
    {
        return AggregateKind::kCount;
    }
    if (name == "sum")
    {
        return AggregateKind::kSum;
    }
    if (name == "avg")
    {
        return AggregateKind::kAvg;
    }
    if (name == "min")
    {
        return AggregateKind::kMin;
    }
    if (name == "max")
    {
        return AggregateKind::kMax;
    }
    return std::nullopt;
}

Result<LogicalType> AggregateType(AggregateKind kind, const LogicalType &argument)
{
    const std::string name(AggregateName(kind));
    switch (kind)
    {
    case AggregateKind::kCountStar:
    case AggregateKind::kCount:
        return LogicalType::BigInt();
    case AggregateKind::kSum:
    case AggregateKind::kAvg:
    {
        const LogicalType type = IsNull(argument) ? LogicalType::BigInt() : argument;
        if (!IsNumeric(type))
        {
            return Status(ErrorCode::kTypeError,
                          "`" + name + "` needs numbers, not " + argument.ToString());
        }
        if (type.Id() == TypeId::kDecimal)
        {
            // A sum has room for 38 digits, an average the 18 of its values' type.
            return kind == AggregateKind::kSum
                       ? LogicalType::Decimal(kMaxWideDecimalPrecision, type.Scale())
                   : type.IsWideDecimal()
                       ? LogicalType::Decimal(kMaxWideDecimalPrecision, std::max(type.Scale(), 6))
                       : LogicalType::Decimal(
                             kMaxDecimalPrecision,
                             std::min(kMaxDecimalPrecision, std::max(type.Scale(), 6)));
        }
        if (kind == AggregateKind::kAvg || IsFloat(type))
        {
            return LogicalType::Double();
        }
        return LogicalType::BigInt();
    }
    case AggregateKind::kMin:
    case AggregateKind::kMax:
        return argument;
    }
    return argument;
}

} // namespace mapsql
