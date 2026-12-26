#pragma once

#include "common/endian.h"
#include "common/status.h"
#include "storage/page.h"
#include "types/value.h"

#include <cstddef>
#include <cstdint>
#include <span>

namespace mapsql
{

// How values are stored, in records and in column blocks alike.
//
// Fixed-size types take FixedSize() bytes, little-endian: BOOLEAN is one byte (0 or 1);
// SMALLINT, INTEGER, BIGINT, DATE, TIME, TIMESTAMP and DECIMAL's unscaled number are two's
// complement; REAL and DOUBLE are their IEEE 754 bits.
//
// Variable-size types (TEXT, VARCHAR, BLOB) store their bytes as they are. One that is too big to
// keep in its page moves to an overflow chain and leaves a 12-byte reference behind:
// u32 first page, u64 length.

// Writes a non-NULL value of a fixed-size type.
void StoreFixedValue(const Value &value, std::byte *out) noexcept;
// Reads a fixed-size value. kCorruption for a BOOLEAN byte other than 0 or 1.
Result<Value> LoadFixedValue(const LogicalType &type, const std::byte *in);
// A value of a variable-size type from its bytes.
Value MakeVariableValue(const LogicalType &type, std::span<const std::byte> bytes);
// What a vector holds for a fixed-size value (execution/vector.h): BOOLEAN as 0 or 1, the
// integer types, dates and times as their numbers, DECIMAL as its unscaled number; REAL and
// DOUBLE as a double. kCorruption for a BOOLEAN byte other than 0 or 1.
Result<std::int64_t> LoadFixedInteger(const LogicalType &type, const std::byte *in);
double LoadFixedFloat(const LogicalType &type, const std::byte *in) noexcept;

// A stored value before it is decoded: NULL, a fixed-size value's FixedSize() bytes, a
// variable-size value's bytes, or (with `overflow`) the reference to its overflow chain.
struct StoredField
{
    bool null = false;
    bool overflow = false;
    std::span<const std::byte> bytes;
};

inline constexpr std::size_t kOverflowRefSize = 12;

struct OverflowRef
{
    PageId first;
    std::uint64_t length;
};

inline void StoreOverflowRef(const OverflowRef &ref, std::byte *out) noexcept
{
    StorePageId(out, ref.first);
    StoreLe(out + 4, ref.length);
}

inline OverflowRef LoadOverflowRef(const std::byte *in) noexcept
{
    return {LoadPageId(in), LoadLe<std::uint64_t>(in + 4)};
}

// A value's bytes as a byte span (for TEXT, VARCHAR and BLOB).
inline std::span<const std::byte> ValueBytes(const Value &value) noexcept
{
    const std::string_view bytes = value.GetBytes();
    return std::as_bytes(std::span(bytes.data(), bytes.size()));
}

// Whether `value` can be stored in a column of type `column` without conversion: it is NULL or
// has the column's type, where TEXT and VARCHAR count as one, and a DECIMAL needs the column's
// scale. (Checking VARCHAR lengths and DECIMAL precisions is the table's job.)
bool IsStorableAs(const Value &value, const LogicalType &column) noexcept;

// The largest value MapSQL stores: 1 GiB.
inline constexpr std::uint64_t kMaxValueSize = std::uint64_t{1} << 30;

} // namespace mapsql
