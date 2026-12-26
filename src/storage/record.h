#pragma once

#include "common/status.h"
#include "storage/pager.h"
#include "storage/value_codec.h"
#include "types/type.h"
#include "types/value.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace mapsql
{

// Encodes rows as records: byte strings that hold one value per column of a fixed list of types.
// A record is laid out as
//
//     null bitmap     (n + 7) / 8 bytes; bit i (in byte i / 8, from the low bit) is set when
//                     column i is NULL
//     fixed area      each column in order: a fixed-size type takes its size; TEXT, VARCHAR and
//                     BLOB take 8 bytes, a u32 offset of their bytes in the record and a u32
//                     length. A set top bit in the length means the bytes are an overflow
//                     reference. NULLs keep their space, filled with zeros.
//     variable area   the bytes of the variable-size values
//
// so any column can be read without decoding the others. See storage/value_codec.h for how each
// type is stored.
class RecordFormat
{
public:
    explicit RecordFormat(std::vector<LogicalType> types);

    const std::vector<LogicalType> &Types() const noexcept { return types_; }
    std::size_t ColumnCount() const noexcept { return types_.size(); }
    // The size of a record when every variable-size value is NULL or moved to an overflow chain:
    // the smallest `max_size` that Encode() accepts.
    std::size_t MinimumSize() const noexcept { return fixed_end_ + variable_reserve_; }

    // Encodes `values` (one per column, each IsStorableAs() its column's type) in at most
    // `max_size` bytes. A variable-size value longer than `largest_inline` moves to an overflow
    // chain in `pager`; then, while the record is still too big, so does its largest value.
    Result<std::vector<std::byte>> Encode(std::span<const Value> values, Pager &pager,
                                          std::size_t max_size,
                                          std::size_t largest_inline = SIZE_MAX) const;

    // Decodes the columns listed in `columns`, in that order, into `out` (replacing its contents).
    Status Decode(std::span<const std::byte> record, Pager &pager,
                  std::span<const std::uint32_t> columns, std::vector<Value> &out) const;
    // Decodes every column.
    Status DecodeAll(std::span<const std::byte> record, Pager &pager,
                     std::vector<Value> &out) const;
    Result<Value> DecodeColumn(std::span<const std::byte> record, Pager &pager,
                               std::uint32_t column) const;
    // A column's stored bytes, undecoded, for readers that copy them into vectors.
    Result<StoredField> FieldAt(std::span<const std::byte> record, std::uint32_t column) const;

    // Frees the overflow chains that `record` refers to.
    Status FreeOverflow(std::span<const std::byte> record, Pager &pager) const;

private:
    Status CheckSize(std::span<const std::byte> record) const;

    std::vector<LogicalType> types_;
    std::vector<std::uint32_t> offsets_; // of each column's fixed-area entry
    std::vector<std::uint32_t> sizes_;   // of each fixed-size column's value; 0 if variable
    std::size_t fixed_end_ = 0;
    std::size_t variable_reserve_ = 0; // 12 bytes per variable-size column
};

} // namespace mapsql
