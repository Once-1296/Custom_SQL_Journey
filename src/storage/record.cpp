#include "storage/record.h"

#include "storage/overflow.h"
#include "storage/value_codec.h"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <string>
#include <utility>

namespace mapsql
{
namespace
{

constexpr std::uint32_t kWideOverflowFlag = 0x8000'0000;
constexpr std::uint16_t kCompactOverflowFlag = 0x8000;
// A compact entry's u16 reaches this far, less its overflow bit.
constexpr std::size_t kLargestCompactRecord = 0x7FFF;

std::size_t EntrySize(RecordVersion version) noexcept
{
    return version == RecordVersion::kCompact ? 4 : 8;
}

bool IsNullAt(std::span<const std::byte> record, std::size_t column)
{
    return (std::to_integer<unsigned>(record[column / 8]) >> (column % 8) & 1) != 0;
}

} // namespace

RecordFormat::RecordFormat(std::vector<LogicalType> types, RecordVersion version)
    : types_(std::move(types)), version_(version)
{
    std::size_t offset = (types_.size() + 7) / 8;
    for (const LogicalType &type : types_)
    {
        assert(type.IsValid());
        offsets_.push_back(static_cast<std::uint32_t>(offset));
        if (type.IsVariableSize())
        {
            sizes_.push_back(0);
            offset += EntrySize(version_);
            variable_reserve_ += kOverflowRefSize;
        }
        else
        {
            sizes_.push_back(static_cast<std::uint32_t>(type.FixedSize()));
            offset += type.FixedSize();
        }
    }
    fixed_end_ = offset;
}

void RecordFormat::StoreEntry(std::byte *entry, std::size_t offset, std::size_t length,
                              bool overflow) const noexcept
{
    if (version_ == RecordVersion::kCompact)
    {
        assert(offset < kCompactOverflowFlag && length < kCompactOverflowFlag);
        StoreLe(entry, static_cast<std::uint16_t>(offset));
        StoreLe(entry + 2,
                static_cast<std::uint16_t>(length | (overflow ? kCompactOverflowFlag : 0)));
        return;
    }
    StoreLe(entry, static_cast<std::uint32_t>(offset));
    StoreLe(entry + 4, static_cast<std::uint32_t>(length | (overflow ? kWideOverflowFlag : 0)));
}

RecordFormat::Entry RecordFormat::LoadEntry(const std::byte *entry) const noexcept
{
    if (version_ == RecordVersion::kCompact)
    {
        const std::uint16_t length = LoadLe<std::uint16_t>(entry + 2);
        return {LoadLe<std::uint16_t>(entry),
                static_cast<std::uint32_t>(length & ~kCompactOverflowFlag),
                (length & kCompactOverflowFlag) != 0};
    }
    const std::uint32_t length = LoadLe<std::uint32_t>(entry + 4);
    return {LoadLe<std::uint32_t>(entry), length & ~kWideOverflowFlag,
            (length & kWideOverflowFlag) != 0};
}

Result<std::vector<std::byte>> RecordFormat::Encode(std::span<const Value> values, Pager &pager,
                                                    std::size_t max_size,
                                                    std::size_t largest_inline) const
{
    std::vector<std::byte> record;
    MAPSQL_RETURN_IF_ERROR(EncodeInto(values, pager, record, max_size, largest_inline));
    return record;
}

Status RecordFormat::EncodeInto(std::span<const Value> values, Pager &pager,
                                std::vector<std::byte> &record, std::size_t max_size,
                                std::size_t largest_inline) const
{
    assert(values.size() == types_.size());
    if (version_ == RecordVersion::kCompact)
    {
        max_size = std::min(max_size, kLargestCompactRecord);
    }
    assert(max_size >= MinimumSize());
    // Which values move to overflow chains: a word of bits for up to 64 columns, so that most
    // records need no allocation for it.
    std::uint64_t spill_word = 0;
    std::vector<bool> spill_bits(types_.size() > 64 ? types_.size() : 0, false);
    struct Spill
    {
        std::uint64_t &word;
        std::vector<bool> &bits;
        bool operator[](std::size_t i) const
        {
            return bits.empty() ? (word >> i & 1) != 0 : static_cast<bool>(bits[i]);
        }
        void Set(std::size_t i, bool on)
        {
            if (bits.empty())
            {
                word = on ? word | (std::uint64_t{1} << i) : word & ~(std::uint64_t{1} << i);
            }
            else
            {
                bits[i] = on;
            }
        }
    } spill{spill_word, spill_bits};
    std::size_t size = fixed_end_;
    for (std::size_t i = 0; i < types_.size(); ++i)
    {
        assert(IsStorableAs(values[i], types_[i]));
        if (types_[i].IsVariableSize() && !values[i].IsNull())
        {
            const std::size_t length = values[i].GetBytes().size();
            spill.Set(i, length > largest_inline && length > kOverflowRefSize);
            size += spill[i] ? kOverflowRefSize : length;
        }
    }
    while (size > max_size)
    {
        std::size_t largest = types_.size();
        for (std::size_t i = 0; i < types_.size(); ++i)
        {
            if (types_[i].IsVariableSize() && !values[i].IsNull() && !spill[i] &&
                values[i].GetBytes().size() > kOverflowRefSize &&
                (largest == types_.size() ||
                 values[i].GetBytes().size() > values[largest].GetBytes().size()))
            {
                largest = i;
            }
        }
        assert(largest < types_.size() && "MinimumSize() guarantees a value to move");
        spill.Set(largest, true);
        size -= values[largest].GetBytes().size() - kOverflowRefSize;
    }

    record.assign(size, std::byte{0});
    std::vector<PageId> chains; // freed again if a later one fails
    std::size_t variable_offset = fixed_end_;
    for (std::size_t i = 0; i < types_.size(); ++i)
    {
        std::byte *entry = record.data() + offsets_[i];
        if (values[i].IsNull())
        {
            record[i / 8] |= static_cast<std::byte>(1u << (i % 8));
            continue;
        }
        if (!types_[i].IsVariableSize())
        {
            StoreFixedValue(values[i], entry);
            continue;
        }
        const std::span<const std::byte> bytes = ValueBytes(values[i]);
        std::size_t length = bytes.size();
        if (spill[i])
        {
            Result<PageId> first = WriteOverflow(pager, bytes);
            if (!first.IsOk())
            {
                for (const PageId chain : chains)
                {
                    static_cast<void>(mapsql::FreeOverflow(pager, chain));
                }
                return std::move(first).GetStatus();
            }
            chains.push_back(*first);
            StoreOverflowRef({*first, bytes.size()}, record.data() + variable_offset);
            length = kOverflowRefSize;
        }
        else if (!bytes.empty())
        {
            std::memcpy(record.data() + variable_offset, bytes.data(), bytes.size());
        }
        StoreEntry(entry, variable_offset, length, spill[i]);
        variable_offset += length;
    }
    assert(variable_offset == size);
    return Status::Ok();
}

Status RecordFormat::CheckSize(std::span<const std::byte> record) const
{
    if (record.size() < fixed_end_)
    {
        return DamagedFile("a record is too short for its columns");
    }
    return Status::Ok();
}

Result<StoredField> RecordFormat::FieldAt(std::span<const std::byte> record,
                                          std::uint32_t column) const
{
    assert(column < types_.size());
    MAPSQL_RETURN_IF_ERROR(CheckSize(record));
    if (IsNullAt(record, column))
    {
        return StoredField{.null = true, .overflow = false, .bytes = {}};
    }
    const std::byte *entry = record.data() + offsets_[column];
    if (sizes_[column] != 0)
    {
        return StoredField{.null = false, .overflow = false, .bytes = {entry, sizes_[column]}};
    }
    const auto [offset, stored, overflow] = LoadEntry(entry);
    if (offset < fixed_end_ || std::size_t{offset} + stored > record.size() ||
        (overflow && stored != kOverflowRefSize))
    {
        return DamagedFile("a record's value lies outside it");
    }
    return StoredField{
        .null = false, .overflow = overflow, .bytes = record.subspan(offset, stored)};
}

Result<Value> RecordFormat::DecodeColumn(std::span<const std::byte> record, Pager &pager,
                                         std::uint32_t column) const
{
    MAPSQL_ASSIGN_OR_RETURN(const StoredField field, FieldAt(record, column));
    const LogicalType &type = types_[column];
    if (field.null)
    {
        return Value::Null(type);
    }
    if (!type.IsVariableSize())
    {
        return LoadFixedValue(type, field.bytes.data());
    }
    if (!field.overflow)
    {
        return MakeVariableValue(type, field.bytes);
    }
    const OverflowRef ref = LoadOverflowRef(field.bytes.data());
    if (ref.length > kMaxValueSize)
    {
        return DamagedFile("a value is larger than any MapSQL stores");
    }
    MAPSQL_ASSIGN_OR_RETURN(const std::vector<std::byte> bytes,
                            ReadOverflow(pager, ref.first, ref.length));
    return MakeVariableValue(type, bytes);
}

Status RecordFormat::Decode(std::span<const std::byte> record, Pager &pager,
                            std::span<const std::uint32_t> columns, std::vector<Value> &out) const
{
    out.clear();
    out.reserve(columns.size());
    for (const std::uint32_t column : columns)
    {
        MAPSQL_ASSIGN_OR_RETURN(Value value, DecodeColumn(record, pager, column));
        out.push_back(std::move(value));
    }
    return Status::Ok();
}

Status RecordFormat::DecodeAll(std::span<const std::byte> record, Pager &pager,
                               std::vector<Value> &out) const
{
    out.clear();
    out.reserve(types_.size());
    for (std::uint32_t column = 0; column < types_.size(); ++column)
    {
        MAPSQL_ASSIGN_OR_RETURN(Value value, DecodeColumn(record, pager, column));
        out.push_back(std::move(value));
    }
    return Status::Ok();
}

Status RecordFormat::FreeOverflow(std::span<const std::byte> record, Pager &pager) const
{
    MAPSQL_RETURN_IF_ERROR(CheckSize(record));
    for (std::uint32_t column = 0; column < types_.size(); ++column)
    {
        if (!types_[column].IsVariableSize() || IsNullAt(record, column))
        {
            continue;
        }
        const auto [offset, length, overflow] = LoadEntry(record.data() + offsets_[column]);
        static_cast<void>(length);
        if (!overflow)
        {
            continue;
        }
        if (std::size_t{offset} + kOverflowRefSize > record.size())
        {
            return DamagedFile("a record's value lies outside it");
        }
        MAPSQL_RETURN_IF_ERROR(
            mapsql::FreeOverflow(pager, LoadOverflowRef(record.data() + offset).first));
    }
    return Status::Ok();
}

} // namespace mapsql
