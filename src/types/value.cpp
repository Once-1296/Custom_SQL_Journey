#include "types/value.h"

#include "types/datetime.h"

#include <bit>
#include <cassert>
#include <charconv>
#include <ostream>
#include <utility>

namespace mapsql
{
namespace
{

template <typename Number>
std::string ShortestText(Number value)
{
    char text[64];
    const auto [end, error] = std::to_chars(text, text + sizeof(text), value);
    assert(error == std::errc());
    return std::string(text, end);
}

std::string DecimalText(std::int64_t unscaled, int scale)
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

} // namespace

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

Value Value::Decimal(std::int64_t unscaled, LogicalType type) noexcept
{
    assert(type.Id() == TypeId::kDecimal);
    return Value(type, unscaled);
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
    assert(!null_ && type_.IsVariableSize());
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
        return ShortestText(static_cast<float>(GetDouble()));
    case TypeId::kDouble:
        return ShortestText(GetDouble());
    case TypeId::kDecimal:
        return DecimalText(bits_, type_.Scale());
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
