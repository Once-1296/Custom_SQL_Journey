#include "execution/vector.h"

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstring>

namespace mapsql
{

PhysicalType PhysicalOf(const LogicalType &type) noexcept
{
    switch (type.Id())
    {
    case TypeId::kReal:
    case TypeId::kDouble:
        return PhysicalType::kFloat;
    case TypeId::kText:
    case TypeId::kVarchar:
    case TypeId::kBlob:
        return PhysicalType::kString;
    case TypeId::kDecimal:
        return type.IsWideDecimal() ? PhysicalType::kString : PhysicalType::kInteger;
    case TypeId::kInvalid:
    case TypeId::kBoolean:
    case TypeId::kSmallInt:
    case TypeId::kInteger:
    case TypeId::kBigInt:
    case TypeId::kDate:
    case TypeId::kTime:
    case TypeId::kTimestamp:
        return PhysicalType::kInteger;
    }
    return PhysicalType::kInteger;
}

Vector::Vector(LogicalType type, std::size_t size) : type_(type), physical_(PhysicalOf(type))
{
    Resize(size);
}

Vector::Vector(const Vector &other)
    : type_(other.type_), physical_(other.physical_), nulls_(other.nulls_),
      integers_(other.integers_), floats_(other.floats_),
      strings_(other.strings_.begin(),
               other.strings_.begin() +
                   static_cast<std::ptrdiff_t>(std::min(other.Size(), other.strings_.size())))
{
}

Vector &Vector::operator=(const Vector &other)
{
    if (this == &other)
    {
        return *this;
    }
    type_ = other.type_;
    physical_ = other.physical_;
    nulls_ = other.nulls_;
    integers_ = other.integers_;
    floats_ = other.floats_;
    const std::size_t strings = std::min(other.Size(), other.strings_.size());
    if (strings_.size() < strings)
    {
        strings_.resize(strings);
    }
    for (std::size_t row = 0; row < strings; ++row)
    {
        if (other.nulls_[row] == 0)
        {
            strings_[row] = other.strings_[row];
        }
    }
    return *this;
}

void Vector::Resize(std::size_t size)
{
    nulls_.resize(size, 1);
    switch (physical_)
    {
    case PhysicalType::kInteger:
        integers_.resize(size);
        break;
    case PhysicalType::kFloat:
        floats_.resize(size);
        break;
    case PhysicalType::kString:
        // Never smaller: the strings past the end keep their memory for the next batch.
        if (strings_.size() < size)
        {
            strings_.resize(size);
        }
        break;
    }
}

void Vector::Reset(std::size_t size)
{
    nulls_.assign(size, 1);
    Resize(size);
}

Value Vector::GetValue(std::size_t row) const
{
    if (IsNull(row))
    {
        return Value::Null(type_);
    }
    switch (type_.Id())
    {
    case TypeId::kInvalid:
        return Value::Null(type_);
    case TypeId::kBoolean:
        return Value::Boolean(integers_[row] != 0);
    case TypeId::kSmallInt:
        return Value::SmallInt(static_cast<std::int16_t>(integers_[row]));
    case TypeId::kInteger:
        return Value::Integer(static_cast<std::int32_t>(integers_[row]));
    case TypeId::kBigInt:
        return Value::BigInt(integers_[row]);
    case TypeId::kReal:
        return Value::Real(static_cast<float>(floats_[row]));
    case TypeId::kDouble:
        return Value::Double(floats_[row]);
    case TypeId::kDecimal:
        if (physical_ == PhysicalType::kString)
        {
            return Value::WideDecimal(Int128::Decode(strings_[row]), type_);
        }
        return Value::Decimal(integers_[row], type_);
    case TypeId::kText:
    case TypeId::kVarchar:
        return Value::Text(strings_[row], type_);
    case TypeId::kBlob:
        return Value::Blob(strings_[row]);
    case TypeId::kDate:
        return Value::Date(static_cast<std::int32_t>(integers_[row]));
    case TypeId::kTime:
        return Value::Time(integers_[row]);
    case TypeId::kTimestamp:
        return Value::Timestamp(integers_[row]);
    }
    return Value::Null(type_);
}

void Vector::SetValue(std::size_t row, const Value &value)
{
    if (value.IsNull())
    {
        SetNull(row);
        return;
    }
    assert(PhysicalOf(value.Type()) == physical_);
    switch (physical_)
    {
    case PhysicalType::kInteger:
        SetInteger(row, value.Type().Id() == TypeId::kBoolean ? (value.GetBoolean() ? 1 : 0)
                                                              : value.GetInteger());
        break;
    case PhysicalType::kFloat:
        SetFloat(row, value.GetDouble());
        break;
    case PhysicalType::kString:
        SetString(row, std::string(value.GetBytes()));
        break;
    }
}

void Vector::Append(const Value &value)
{
    Resize(Size() + 1);
    SetValue(Size() - 1, value);
}

void Vector::CopyRow(const Vector &source, std::size_t from, std::size_t to)
{
    assert(source.physical_ == physical_);
    nulls_[to] = source.nulls_[from];
    if (nulls_[to] != 0)
    {
        return;
    }
    switch (physical_)
    {
    case PhysicalType::kInteger:
        integers_[to] = source.integers_[from];
        break;
    case PhysicalType::kFloat:
        floats_[to] = source.floats_[from];
        break;
    case PhysicalType::kString:
        strings_[to] = source.strings_[from];
        break;
    }
}

void Vector::MoveRow(Vector &source, std::size_t from, std::size_t to)
{
    if (physical_ == PhysicalType::kString && source.nulls_[from] == 0)
    {
        assert(source.physical_ == physical_);
        nulls_[to] = 0;
        strings_[to] = std::move(source.strings_[from]);
        return;
    }
    CopyRow(source, from, to);
}

void Vector::AppendRow(const Vector &source, std::size_t row)
{
    Resize(Size() + 1);
    CopyRow(source, row, Size() - 1);
}

void Vector::KeepRows(std::span<const std::uint32_t> rows)
{
    for (std::size_t i = 0; i < rows.size(); ++i)
    {
        const std::size_t from = rows[i];
        assert(from >= i && from < Size());
        if (from == i)
        {
            continue;
        }
        nulls_[i] = nulls_[from];
        switch (physical_)
        {
        case PhysicalType::kInteger:
            integers_[i] = integers_[from];
            break;
        case PhysicalType::kFloat:
            floats_[i] = floats_[from];
            break;
        case PhysicalType::kString:
            strings_[i].swap(strings_[from]); // the dropped row's memory moves back
            break;
        }
    }
    Resize(rows.size());
}

void DataChunk::Initialize(std::span<const LogicalType> types)
{
    columns.clear();
    for (const LogicalType &type : types)
    {
        columns.emplace_back(type);
    }
    size = 0;
}

void DataChunk::Reset()
{
    for (Vector &column : columns)
    {
        column.Reset(0);
    }
    size = 0;
}

std::vector<LogicalType> DataChunk::Types() const
{
    std::vector<LogicalType> types;
    for (const Vector &column : columns)
    {
        types.push_back(column.Type());
    }
    return types;
}

std::vector<Value> DataChunk::Row(std::size_t row) const
{
    std::vector<Value> values;
    for (const Vector &column : columns)
    {
        values.push_back(column.GetValue(row));
    }
    return values;
}

void DataChunk::AppendRow(std::span<const Value> values)
{
    assert(values.size() == columns.size());
    for (std::size_t i = 0; i < columns.size(); ++i)
    {
        columns[i].Append(values[i]);
    }
    ++size;
}

void DataChunk::AppendRow(const DataChunk &source, std::size_t row)
{
    assert(source.columns.size() == columns.size());
    for (std::size_t i = 0; i < columns.size(); ++i)
    {
        columns[i].AppendRow(source.columns[i], row);
    }
    ++size;
}

void DataChunk::KeepRows(std::span<const std::uint32_t> rows)
{
    for (Vector &column : columns)
    {
        column.KeepRows(rows);
    }
    size = rows.size();
}

void AppendKey(const Vector &vector, std::size_t row, std::string &key)
{
    if (vector.IsNull(row))
    {
        key += '\0';
        return;
    }
    key += '\1';
    std::uint64_t bits = 0;
    switch (vector.Physical())
    {
    case PhysicalType::kInteger:
        bits = static_cast<std::uint64_t>(vector.GetInteger(row));
        break;
    case PhysicalType::kFloat:
    {
        const double value = vector.GetFloat(row);
        bits = std::bit_cast<std::uint64_t>(value == 0 ? 0.0 : value);
        break;
    }
    case PhysicalType::kString:
    {
        const std::string &text = vector.GetString(row);
        bits = text.size();
        char length[8];
        std::memcpy(length, &bits, sizeof(length));
        key.append(length, sizeof(length));
        key += text;
        return;
    }
    }
    char payload[8];
    std::memcpy(payload, &bits, sizeof(payload));
    key.append(payload, sizeof(payload));
}

int CompareRows(const Vector &a, std::size_t a_row, const Vector &b, std::size_t b_row) noexcept
{
    assert(a.Physical() == b.Physical());
    switch (a.Physical())
    {
    case PhysicalType::kInteger:
    {
        const std::int64_t x = a.GetInteger(a_row);
        const std::int64_t y = b.GetInteger(b_row);
        return x < y ? -1 : x > y ? 1 : 0;
    }
    case PhysicalType::kFloat:
    {
        const double x = a.GetFloat(a_row);
        const double y = b.GetFloat(b_row);
        return x < y ? -1 : x > y ? 1 : 0;
    }
    case PhysicalType::kString:
    {
        const int order = a.GetString(a_row).compare(b.GetString(b_row));
        return order < 0 ? -1 : order > 0 ? 1 : 0;
    }
    }
    return 0;
}

} // namespace mapsql
