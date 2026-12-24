#pragma once

#include "layout/layout.h"
#include "types/type.h"
#include "types/value.h"

#include <algorithm>
#include <random>
#include <string>
#include <vector>

namespace mapsql::test
{

inline LogicalType RandomType(std::mt19937_64 &rng)
{
    static const std::vector<LogicalType> kTypes = {
        LogicalType::Boolean(),      LogicalType::SmallInt(), LogicalType::Integer(),
        LogicalType::BigInt(),       LogicalType::Real(),     LogicalType::Double(),
        LogicalType::Decimal(12, 3), LogicalType::Text(),     LogicalType::Varchar(40),
        LogicalType::Blob(),         LogicalType::Date(),     LogicalType::Time(),
        LogicalType::Timestamp()};
    return kTypes[std::uniform_int_distribution<std::size_t>(0, kTypes.size() - 1)(rng)];
}

// A random value of `type`: NULL one time in five. Text is sometimes long enough to need an
// overflow chain, and drawn from a small alphabet so dictionaries see repeats.
inline Value RandomValue(std::mt19937_64 &rng, const LogicalType &type)
{
    const auto pick = [&](std::int64_t low, std::int64_t high)
    { return std::uniform_int_distribution<std::int64_t>(low, high)(rng); };
    if (pick(0, 4) == 0)
    {
        return Value::Null(type);
    }
    switch (type.Id())
    {
    case TypeId::kBoolean:
        return Value::Boolean(pick(0, 1) == 1);
    case TypeId::kSmallInt:
        return Value::SmallInt(static_cast<std::int16_t>(pick(-32768, 32767)));
    case TypeId::kInteger:
        return Value::Integer(static_cast<std::int32_t>(pick(-50, 50)));
    case TypeId::kBigInt:
        return Value::BigInt(pick(-9'000'000'000'000'000'000, 9'000'000'000'000'000'000));
    case TypeId::kReal:
        return Value::Real(static_cast<float>(pick(-1000, 1000)) / 8.0f);
    case TypeId::kDouble:
        return Value::Double(static_cast<double>(pick(-1'000'000, 1'000'000)) / 3.0);
    case TypeId::kDecimal:
        return Value::Decimal(pick(-999'999'999'999, 999'999'999'999), type);
    case TypeId::kDate:
        return Value::Date(static_cast<std::int32_t>(pick(-719'162, 2'932'896)));
    case TypeId::kTime:
        return Value::Time(pick(0, 86'399'999'999));
    case TypeId::kTimestamp:
        return Value::Timestamp(pick(-1'000'000'000'000'000, 1'000'000'000'000'000));
    case TypeId::kText:
    case TypeId::kVarchar:
    case TypeId::kBlob:
    {
        const std::int64_t length = pick(0, 9) == 0 ? pick(0, 5000) : pick(0, 12);
        std::string bytes(static_cast<std::size_t>(length), 'a');
        for (char &c : bytes)
        {
            c = static_cast<char>('a' + pick(0, 2));
        }
        if (type.Id() == TypeId::kVarchar)
        {
            bytes.resize(std::min<std::size_t>(bytes.size(), type.MaxLength()));
        }
        return type.Id() == TypeId::kBlob ? Value::Blob(bytes) : Value::Text(bytes, type);
    }
    case TypeId::kInvalid:
        break;
    }
    return Value();
}

inline std::vector<Value> RandomRow(std::mt19937_64 &rng, const std::vector<LogicalType> &types)
{
    std::vector<Value> row;
    for (const LogicalType &type : types)
    {
        row.push_back(RandomValue(rng, type));
    }
    return row;
}

// A random hybrid layout: the columns shuffled into random groups of random formats, with
// dictionary encoding on some column-format columns.
inline Layout RandomHybridLayout(std::mt19937_64 &rng, std::size_t columns,
                                 std::uint32_t row_group_size)
{
    std::vector<std::uint32_t> order(columns);
    for (std::size_t i = 0; i < columns; ++i)
    {
        order[i] = static_cast<std::uint32_t>(i);
    }
    std::shuffle(order.begin(), order.end(), rng);
    Layout layout;
    layout.kind = LayoutKind::kHybrid;
    layout.row_group_size = row_group_size;
    layout.encodings.assign(columns, Encoding::kPlain);
    for (std::size_t i = 0; i < columns;)
    {
        const std::size_t size = std::uniform_int_distribution<std::size_t>(1, columns - i)(rng);
        ColumnGroup group;
        group.format =
            std::bernoulli_distribution(0.5)(rng) ? GroupFormat::kRow : GroupFormat::kColumn;
        for (std::size_t j = 0; j < size; ++j, ++i)
        {
            group.columns.push_back(order[i]);
            if (group.format == GroupFormat::kColumn && std::bernoulli_distribution(0.5)(rng))
            {
                layout.encodings[order[i]] = Encoding::kDict;
            }
        }
        layout.groups.push_back(std::move(group));
    }
    return layout;
}

} // namespace mapsql::test
