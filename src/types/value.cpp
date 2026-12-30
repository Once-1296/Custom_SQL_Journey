#include "types/value.h"

#include "types/datetime.h"
#include "types/number.h"

#include <bit>
#include <cassert>
#include <ostream>
#include <utility>

namespace mapsql
{

Value Value::Null(LogicalType type) noexcept
{
    Value value;
    value.type_ = type;
    return value;
}

Value Value::Boolean(bool value) noexcept
{
    return Value(LogicalType::Boolean(), value ? 1 : 0);
}

Value Value::SmallInt(std::int16_t value) noexcept
{
    return Value(LogicalType::SmallInt(), value);
}

Value Value::Integer(std::int32_t value) noexcept
{
    return Value(LogicalType::Integer(), value);
}

Value Value::BigInt(std::int64_t value) noexcept
{
    return Value(LogicalType::BigInt(), value);
}

Value Value::Real(float value) noexcept
{
    return Value(LogicalType::Real(), std::bit_cast<std::int64_t>(static_cast<double>(value)));
}

Value Value::Double(double value) noexcept
{
    return Value(LogicalType::Double(), std::bit_cast<std::int64_t>(value));
}

Value Value::Decimal(std::int64_t unscaled, LogicalType type)
{
    assert(type.Id() == TypeId::kDecimal);
    if (type.IsWideDecimal())
    {
        return WideDecimal(unscaled, type);
    }
    return Value(type, unscaled);
}

Value Value::WideDecimal(Int128 unscaled, LogicalType type)
{
    assert(type.IsWideDecimal());
    Value result(type, 0);
    result.bytes_ = unscaled.Encode();
    return result;
}

Int128 Value::GetWideDecimal() const noexcept
{
    return type_.IsWideDecimal() ? Int128::Decode(bytes_) : Int128(bits_);
}

Value Value::Text(std::string value, LogicalType type)
{
    assert(type.IsText());
    Value result(type, 0);
    result.bytes_ = std::move(value);
    return result;
}

Value Value::Blob(std::string bytes)
{
    Value result(LogicalType::Blob(), 0);
    result.bytes_ = std::move(bytes);
    return result;
}

Value Value::Date(std::int32_t days) noexcept
{
    return Value(LogicalType::Date(), days);
}

Value Value::Time(std::int64_t micros) noexcept
{
    return Value(LogicalType::Time(), micros);
}

Value Value::Timestamp(std::int64_t micros) noexcept
{
    return Value(LogicalType::Timestamp(), micros);
}

bool Value::GetBoolean() const noexcept
{
    assert(!null_ && type_.Id() == TypeId::kBoolean);
    return bits_ != 0;
}

std::int64_t Value::GetInteger() const noexcept
{
    assert(!null_ && !type_.IsVariableSize() && type_.Id() != TypeId::kBoolean &&
           type_.Id() != TypeId::kReal && type_.Id() != TypeId::kDouble);
    return bits_;
}

double Value::GetDouble() const noexcept
{
    assert(!null_ && (type_.Id() == TypeId::kReal || type_.Id() == TypeId::kDouble));
    return std::bit_cast<double>(bits_);
}

std::string_view Value::GetBytes() const noexcept
{
    assert(!null_ && (type_.IsVariableSize() || type_.IsWideDecimal()));
    return bytes_;
}

std::string Value::ToString() const
{
    if (null_)
    {
        return "NULL";
    }
    switch (type_.Id())
    {
    case TypeId::kInvalid:
        return "?";
    case TypeId::kBoolean:
        return bits_ != 0 ? "TRUE" : "FALSE";
    case TypeId::kSmallInt:
    case TypeId::kInteger:
    case TypeId::kBigInt:
        return std::to_string(bits_);
    case TypeId::kReal:
        return FormatReal(static_cast<float>(GetDouble()));
    case TypeId::kDouble:
        return FormatDouble(GetDouble());
    case TypeId::kDecimal:
        if (type_.IsWideDecimal())
        {
            return Int128::Decode(bytes_).ToString(type_.Scale());
        }
        return FormatDecimal(bits_, type_.Scale());
    case TypeId::kText:
    case TypeId::kVarchar:
        return bytes_;
    case TypeId::kBlob:
    {
        static constexpr char kHex[] = "0123456789ABCDEF";
        std::string out = "X'";
        for (const char c : bytes_)
        {
            const auto byte = static_cast<unsigned char>(c);
            out += kHex[byte >> 4];
            out += kHex[byte & 0xF];
        }
        return out + "'";
    }
    case TypeId::kDate:
        return FormatDate(static_cast<std::int32_t>(bits_));
    case TypeId::kTime:
        return FormatTime(bits_);
    case TypeId::kTimestamp:
        return FormatTimestamp(bits_);
    }
    return "?";
}

bool Value::operator==(const Value &other) const noexcept
{
    return type_ == other.type_ && null_ == other.null_ &&
           (null_ || (bits_ == other.bits_ && bytes_ == other.bytes_));
}

std::ostream &operator<<(std::ostream &out, const Value &value)
{
    return out << value.Type().ToString() << ' ' << value.ToString();
}

} // namespace mapsql
