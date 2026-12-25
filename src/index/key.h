#pragma once

// Index keys: values encoded so that comparing the bytes (as unsigned bytes, then by length, as
// std::string compares) orders keys as ORDER BY orders the values, and equal bytes mean equal
// values. A key of several columns is their encodings one after another; each encoding is
// prefix-free (no value's encoding starts another's), so a key's first columns are a prefix of
// it, and every key with those values starts with that prefix.
//
// Each column's encoding is a tag, then the value:
//   NULL        0x00                                     (NULL sorts first, as in ORDER BY)
//   BOOLEAN     0x01, then 0x00 or 0x01
//   integers    0x01, then the int64 with its sign bit flipped, big-endian (8 bytes): SMALLINT,
//               INTEGER, BIGINT, DECIMAL (its unscaled value: one column has one scale), DATE,
//               TIME, TIMESTAMP
//   REAL/DOUBLE 0x01, then the double's bits, with all bits flipped for negatives and only the
//               sign bit for the rest, big-endian (-0 is stored as 0, which it equals)
//   text, blobs 0x01, then the bytes with each 0x00 written 0x00 0xFF, then 0x00 0x00
// A descending column has every byte of its encoding flipped, so its order reverses (NULL last).
//
// Index entries end with the row's ID (8 bytes, big-endian), which keeps every entry distinct and
// leaves a key's rows in ID order.

#include "types/value.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace mapsql
{

// Appends one column's encoding.
void AppendKeyPart(std::string &key, const Value &value, bool descending = false);

// The encoding of several columns' values; `descending` (if given) has one flag per value.
std::string EncodeKey(std::span<const Value> values, std::span<const bool> descending = {});

void AppendKeyRowId(std::string &key, std::uint64_t row_id);
// The row ID at the end of an index entry (at least 8 bytes long).
std::uint64_t KeyRowId(std::string_view entry) noexcept;

// The smallest string greater than every string that starts with `prefix`, or nullopt if there
// is none (the prefix is all 0xFF bytes): the end of a range of keys with that prefix.
std::optional<std::string> PrefixEnd(std::string_view prefix);

} // namespace mapsql
