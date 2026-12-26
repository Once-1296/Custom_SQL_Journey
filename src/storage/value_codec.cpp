#include "storage/value_codec.h"

#include <bit>
#include <cassert>
#include <string>

namespace mapsql
{

void StoreFixedValue(const Value &value, std::byte *out) noexcept
{
    assert(!value.IsNull() && !value.Type().IsVariableSize());
    switch (value.Type().Id())
    {
    case TypeId::kBoolean:
        out[0] = value.GetBoolean() ? std::byte{1} : std::byte{0};
        return;
    case TypeId::kSmallInt:
        StoreLe(out, static_cast<std::uint16_t>(value.GetInteger()));
        return;
    case TypeId::kInteger:
    case TypeId::kDate:
        StoreLe(out, static_cast<std::uint32_t>(value.GetInteger()));
        return;
    case TypeId::kReal:
        StoreLe(out, std::bit_cast<std::uint32_t>(static_cast<float>(value.GetDouble())));
        return;
    case TypeId::kDouble:
        StoreLe(out, std::bit_cast<std::uint64_t>(value.GetDouble()));
        return;
    case TypeId::kBigInt:
    case TypeId::kDecimal:
    case TypeId::kTime:
    case TypeId::kTimestamp:
        StoreLeI64(out, value.GetInteger());
        return;
    case TypeId::kText:
    case TypeId::kVarchar:
    case TypeId::kBlob:
    case TypeId::kInvalid:
        break;
    }
    assert(false && "not a fixed-size type");
}

Result<Value> LoadFixedValue(const LogicalType &type, const std::byte *in)
{
    switch (type.Id())
    {
    case TypeId::kBoolean:
        if (std::to_integer<int>(in[0]) > 1)
        {
            return Status(ErrorCode::kCorruption,
                          "the database file is damaged: a BOOLEAN is neither 0 nor 1");
        }
        return Value::Boolean(in[0] == std::byte{1});
    case TypeId::kSmallInt:
        return Value::SmallInt(static_cast<std::int16_t>(LoadLe<std::uint16_t>(in)));
    case TypeId::kInteger:
        return Value::Integer(static_cast<std::int32_t>(LoadLe<std::uint32_t>(in)));
    case TypeId::kDate:
        return Value::Date(static_cast<std::int32_t>(LoadLe<std::uint32_t>(in)));
    case TypeId::kReal:
        return Value::Real(std::bit_cast<float>(LoadLe<std::uint32_t>(in)));
    case TypeId::kDouble:
        return Value::Double(std::bit_cast<double>(LoadLe<std::uint64_t>(in)));
    case TypeId::kBigInt:
        return Value::BigInt(LoadLeI64(in));
    case TypeId::kDecimal:
        return Value::Decimal(LoadLeI64(in), type);
    case TypeId::kTime:
        return Value::Time(LoadLeI64(in));
    case TypeId::kTimestamp:
        return Value::Timestamp(LoadLeI64(in));
    case TypeId::kText:
    case TypeId::kVarchar:
    case TypeId::kBlob:
    case TypeId::kInvalid:
        break;
    }
    assert(false && "not a fixed-size type");
    return Status(ErrorCode::kInternal, "not a fixed-size type");
}

Result<std::int64_t> LoadFixedInteger(const LogicalType &type, const std::byte *in)
{
    switch (type.Id())
    {
    case TypeId::kBoolean:
        if (std::to_integer<int>(in[0]) > 1)
        {
            return Status(ErrorCode::kCorruption,
                          "the database file is damaged: a BOOLEAN is neither 0 nor 1");
        }
        return std::to_integer<std::int64_t>(in[0]);
    case TypeId::kSmallInt:
        return static_cast<std::int16_t>(LoadLe<std::uint16_t>(in));
    case TypeId::kInteger:
    case TypeId::kDate:
        return static_cast<std::int32_t>(LoadLe<std::uint32_t>(in));
    default:
        return LoadLeI64(in); // BIGINT, DECIMAL, TIME, TIMESTAMP
    }
}

double LoadFixedFloat(const LogicalType &type, const std::byte *in) noexcept
{
    if (type.Id() == TypeId::kReal)
    {
        return std::bit_cast<float>(LoadLe<std::uint32_t>(in));
    }
    return std::bit_cast<double>(LoadLe<std::uint64_t>(in));
}

Value MakeVariableValue(const LogicalType &type, std::span<const std::byte> bytes)
{
    std::string text(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    if (type.Id() == TypeId::kBlob)
    {
        return Value::Blob(std::move(text));
    }
    return Value::Text(std::move(text), type);
}

bool IsStorableAs(const Value &value, const LogicalType &column) noexcept
{
    const LogicalType &type = value.Type();
    if (value.IsNull())
    {
        return true;
    }
    if (column.IsText())
    {
        return type.IsText();
    }
    if (column.Id() == TypeId::kDecimal)
    {
        return type.Id() == TypeId::kDecimal && type.Scale() == column.Scale();
    }
    return type == column;
}

} // namespace mapsql
