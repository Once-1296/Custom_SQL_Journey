#include "execution/cast.h"

#include "binder/type_rules.h"
#include "common/sql_text.h"
#include "common/utf8.h"
#include "types/datetime.h"
#include "types/number.h"

#include <algorithm>
#include <cctype>
#include <cmath>

namespace mapsql
{
namespace
{

bool IsDateTime(TypeId id) noexcept
{
    return id == TypeId::kDate || id == TypeId::kTime || id == TypeId::kTimestamp;
}

std::int64_t FloorDivide(std::int64_t a, std::int64_t b) noexcept
{
    const std::int64_t quotient = a / b;
    return (a % b != 0 && (a < 0) != (b < 0)) ? quotient - 1 : quotient;
}

std::string LowerAscii(std::string_view text)
{
    std::string lower(text);
    std::transform(lower.begin(), lower.end(), lower.begin(), [](char c)
                   { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); });
    return lower;
}

bool IsValidUtf8(std::string_view text) noexcept
{
    for (std::size_t i = 0; i < text.size();)
    {
        const Utf8Char c = DecodeUtf8(text, i);
        if (!c.valid)
        {
            return false;
        }
        i += c.length;
    }
    return true;
}

// The text form of a non-NULL value, as CAST(x AS TEXT) gives it.
std::string ToText(const LogicalType &from, const Vector &input, std::size_t row)
{
    switch (from.Id())
    {
    case TypeId::kBoolean:
        return input.GetInteger(row) != 0 ? "TRUE" : "FALSE";
    case TypeId::kSmallInt:
    case TypeId::kInteger:
    case TypeId::kBigInt:
        return std::to_string(input.GetInteger(row));
    case TypeId::kDecimal:
        return FormatDecimal(input.GetInteger(row), from.Scale());
    case TypeId::kReal:
        return FormatReal(static_cast<float>(input.GetFloat(row)));
    case TypeId::kDouble:
        return FormatDouble(input.GetFloat(row));
    case TypeId::kDate:
        return FormatDate(static_cast<std::int32_t>(input.GetInteger(row)));
    case TypeId::kTime:
        return FormatTime(input.GetInteger(row));
    case TypeId::kTimestamp:
        return FormatTimestamp(input.GetInteger(row));
    default:
        return input.GetString(row);
    }
}

// A cast from or to a wide DECIMAL (more than 18 digits), through its Int128 number.
Status CastWideRow(const LogicalType &from, const Vector &input, std::size_t row,
                   const LogicalType &to, Vector &output)
{
    if (from.IsWideDecimal())
    {
        const Int128 unscaled = Int128::Decode(input.GetString(row));
        switch (to.Id())
        {
        case TypeId::kDecimal:
        {
            MAPSQL_ASSIGN_OR_RETURN(const Int128 value, RescaleDecimal(unscaled, from.Scale(), to));
            if (to.IsWideDecimal())
            {
                output.SetString(row, value.Encode());
            }
            else
            {
                output.SetInteger(row, value.ToInt64());
            }
            return Status::Ok();
        }
        case TypeId::kSmallInt:
        case TypeId::kInteger:
        case TypeId::kBigInt:
        {
            MAPSQL_ASSIGN_OR_RETURN(const std::int64_t value,
                                    WideDecimalToInteger(unscaled, from.Scale(), to.Id()));
            output.SetInteger(row, value);
            return Status::Ok();
        }
        case TypeId::kReal:
        case TypeId::kDouble:
        {
            double value = unscaled.ToDouble(from.Scale());
            if (to.Id() == TypeId::kReal)
            {
                MAPSQL_ASSIGN_OR_RETURN(value, FloatToReal(value));
            }
            output.SetFloat(row, value);
            return Status::Ok();
        }
        case TypeId::kText:
        case TypeId::kVarchar:
        {
            std::string text = unscaled.ToString(from.Scale());
            if (to.Id() == TypeId::kVarchar && text.size() > to.MaxLength())
            {
                return Status(ErrorCode::kDataError,
                              TextForMessage(text) + " has " + std::to_string(text.size()) +
                                  " characters, more than " + to.ToString() + " holds");
            }
            output.SetString(row, std::move(text));
            return Status::Ok();
        }
        default:
            return Status(ErrorCode::kTypeError,
                          "can't convert " + from.ToString() + " to " + to.ToString());
        }
    }
    // To a wide DECIMAL.
    Result<Int128> value = Int128(0);
    if (from.IsInteger() || from.Id() == TypeId::kBoolean)
    {
        value = RescaleDecimal(input.GetInteger(row), 0, to);
    }
    else if (from.Id() == TypeId::kDecimal)
    {
        value = RescaleDecimal(input.GetInteger(row), from.Scale(), to);
    }
    else if (IsFloat(from))
    {
        const double number = input.GetFloat(row);
        if (!std::isfinite(number))
        {
            return OutOfRangeError(FormatDouble(number), to);
        }
        value = TextToWideDecimal(FormatDouble(number), to);
    }
    else
    {
        value = TextToWideDecimal(input.GetString(row), to);
    }
    MAPSQL_RETURN_IF_ERROR(value.GetStatus());
    output.SetString(row, value->Encode());
    return Status::Ok();
}

Status CastRow(const LogicalType &from, const Vector &input, std::size_t row, const LogicalType &to,
               Vector &output)
{
    if (from.IsWideDecimal() || to.IsWideDecimal())
    {
        return CastWideRow(from, input, row, to, output);
    }
    const TypeId source = from.Id();
    switch (to.Id())
    {
    case TypeId::kSmallInt:
    case TypeId::kInteger:
    case TypeId::kBigInt:
    {
        Result<std::int64_t> value = std::int64_t{0};
        if (from.IsInteger())
        {
            value = IntegerToInteger(input.GetInteger(row), to.Id());
        }
        else if (source == TypeId::kBoolean)
        {
            value = input.GetInteger(row);
        }
        else if (source == TypeId::kDecimal)
        {
            value = DecimalToInteger(input.GetInteger(row), from.Scale(), to.Id());
        }
        else if (IsFloat(from))
        {
            value = FloatToInteger(input.GetFloat(row), to.Id());
        }
        else
        {
            value = TextToInteger(input.GetString(row), to.Id());
        }
        MAPSQL_RETURN_IF_ERROR(value.GetStatus());
        output.SetInteger(row, *value);
        return Status::Ok();
    }
    case TypeId::kDecimal:
    {
        Result<std::int64_t> value = std::int64_t{0};
        if (from.IsInteger())
        {
            value = IntegerToDecimal(input.GetInteger(row), to);
        }
        else if (source == TypeId::kDecimal)
        {
            value = DecimalToDecimal(input.GetInteger(row), from.Scale(), to);
        }
        else if (IsFloat(from))
        {
            value = FloatToDecimal(input.GetFloat(row), to);
        }
        else
        {
            value = TextToDecimal(input.GetString(row), to);
        }
        MAPSQL_RETURN_IF_ERROR(value.GetStatus());
        output.SetInteger(row, *value);
        return Status::Ok();
    }
    case TypeId::kReal:
    case TypeId::kDouble:
    {
        Result<double> value = 0.0;
        if (from.IsInteger())
        {
            value = static_cast<double>(input.GetInteger(row));
        }
        else if (source == TypeId::kDecimal)
        {
            value = DecimalToFloat(input.GetInteger(row), from.Scale());
        }
        else if (IsFloat(from))
        {
            value = input.GetFloat(row);
        }
        else
        {
            value = TextToFloat(input.GetString(row), to.Id());
        }
        MAPSQL_RETURN_IF_ERROR(value.GetStatus());
        if (to.Id() == TypeId::kReal)
        {
            value = FloatToReal(*value);
            MAPSQL_RETURN_IF_ERROR(value.GetStatus());
        }
        output.SetFloat(row, *value);
        return Status::Ok();
    }
    case TypeId::kBoolean:
        if (from.IsInteger() || source == TypeId::kBoolean)
        {
            output.SetInteger(row, input.GetInteger(row) != 0 ? 1 : 0);
            return Status::Ok();
        }
        else
        {
            const std::string word = LowerAscii(TrimSpace(input.GetString(row)));
            if (word != "true" && word != "false")
            {
                return Status(ErrorCode::kDataError,
                              TextForMessage(input.GetString(row)) +
                                  " isn't a boolean; write 'true' or 'false'");
            }
            output.SetInteger(row, word == "true" ? 1 : 0);
            return Status::Ok();
        }
    case TypeId::kText:
    case TypeId::kVarchar:
    {
        std::string text = ToText(from, input, row);
        if (source == TypeId::kBlob && !IsValidUtf8(text))
        {
            return Status(ErrorCode::kDataError, "the BLOB isn't valid UTF-8, so it can't be TEXT");
        }
        if (to.Id() == TypeId::kVarchar)
        {
            const std::size_t length = CountCharacters(text);
            if (length > to.MaxLength())
            {
                return Status(ErrorCode::kDataError,
                              TextForMessage(text) + " has " + std::to_string(length) +
                                  " characters, more than " + to.ToString() + " holds");
            }
        }
        output.SetString(row, std::move(text));
        return Status::Ok();
    }
    case TypeId::kBlob:
        output.SetString(row, input.GetString(row));
        return Status::Ok();
    case TypeId::kDate:
    {
        if (source == TypeId::kTimestamp)
        {
            output.SetInteger(row, FloorDivide(input.GetInteger(row), kMicrosPerDay));
            return Status::Ok();
        }
        if (source == TypeId::kDate)
        {
            output.SetInteger(row, input.GetInteger(row));
            return Status::Ok();
        }
        MAPSQL_ASSIGN_OR_RETURN(const std::int32_t days, ParseDate(input.GetString(row)));
        output.SetInteger(row, days);
        return Status::Ok();
    }
    case TypeId::kTime:
    {
        if (source == TypeId::kTimestamp)
        {
            const std::int64_t micros = input.GetInteger(row);
            output.SetInteger(row, micros - FloorDivide(micros, kMicrosPerDay) * kMicrosPerDay);
            return Status::Ok();
        }
        if (source == TypeId::kTime)
        {
            output.SetInteger(row, input.GetInteger(row));
            return Status::Ok();
        }
        MAPSQL_ASSIGN_OR_RETURN(const std::int64_t micros, ParseTime(input.GetString(row)));
        output.SetInteger(row, micros);
        return Status::Ok();
    }
    case TypeId::kTimestamp:
    {
        if (source == TypeId::kDate)
        {
            output.SetInteger(row, input.GetInteger(row) * kMicrosPerDay);
            return Status::Ok();
        }
        if (source == TypeId::kTimestamp)
        {
            output.SetInteger(row, input.GetInteger(row));
            return Status::Ok();
        }
        MAPSQL_ASSIGN_OR_RETURN(const std::int64_t micros, ParseTimestamp(input.GetString(row)));
        output.SetInteger(row, micros);
        return Status::Ok();
    }
    case TypeId::kInvalid:
        output.SetNull(row);
        return Status::Ok();
    }
    return Status(ErrorCode::kInternal, "an unknown cast");
}

} // namespace

std::size_t CountCharacters(std::string_view text) noexcept
{
    std::size_t count = 0;
    for (std::size_t i = 0; i < text.size(); ++count)
    {
        i += DecodeUtf8(text, i).length;
    }
    return count;
}

bool CanCast(const LogicalType &from, const LogicalType &to)
{
    const TypeId source = from.Id();
    const TypeId target = to.Id();
    if (IsNull(from) || from == to || (from.IsText() && to.IsText()))
    {
        return true;
    }
    if (IsNumeric(from) && IsNumeric(to))
    {
        return true;
    }
    if (from.IsText() || to.IsText())
    {
        // Text converts to and from every type: numbers, BOOLEAN, dates and times, and BLOB.
        const TypeId other = from.IsText() ? target : source;
        return other != TypeId::kInvalid;
    }
    if ((source == TypeId::kBoolean && to.IsInteger()) ||
        (from.IsInteger() && target == TypeId::kBoolean))
    {
        return true;
    }
    if (IsDateTime(source) && IsDateTime(target))
    {
        return (source == TypeId::kDate && target == TypeId::kTimestamp) ||
               (source == TypeId::kTimestamp && target != TypeId::kTimestamp);
    }
    return false;
}

Status CastVector(const Vector &input, const Selection &rows, Vector &output)
{
    const LogicalType from = input.Type();
    const LogicalType to = output.Type();
    Status status;
    rows.ForEach(
        [&](std::size_t row)
        {
            if (!status.IsOk())
            {
                return;
            }
            if (input.IsNull(row))
            {
                output.SetNull(row);
                return;
            }
            status = CastRow(from, input, row, to, output);
        });
    return status;
}

Result<Value> CastValue(const Value &value, const LogicalType &target)
{
    Vector input(value.Type(), 1);
    input.SetValue(0, value);
    Vector output(target, 1);
    MAPSQL_RETURN_IF_ERROR(CastVector(input, Selection::All(1), output));
    return output.GetValue(0);
}

Result<std::optional<Value>> CastExactly(const Value &value, const LogicalType &target)
{
    if (value.IsNull())
    {
        return std::optional<Value>(Value::Null(target));
    }
    if (value.Type() == target)
    {
        return std::optional<Value>(value);
    }
    Result<Value> cast = CastValue(value, target);
    if (!cast.IsOk())
    {
        return std::optional<Value>();
    }
    Result<Value> back = CastValue(*cast, value.Type());
    if (!back.IsOk() || !(*back == value))
    {
        return std::optional<Value>();
    }
    return std::optional<Value>(std::move(*cast));
}

} // namespace mapsql
