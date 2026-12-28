#pragma once

#include "common/endian.h"
#include "common/hot.h"
#include "common/status.h"
#include "execution/vector.h"
#include "storage/pager.h"
#include "storage/value_codec.h"
#include "types/type.h"

#include <bit>
#include <cstddef>
#include <cstdint>

namespace mapsql
{

// How a column's values are stored, worked out once for a column so that loops over its values
// needn't look at its type: a fixed-size kind, or variable-size bytes.
enum class StoredKind : std::uint8_t
{
    kBoolean,
    kInt16,
    kInt32,
    kInt64,
    kFloat32,
    kFloat64,
    kBytes,
};

StoredKind StoredKindOf(const LogicalType &type) noexcept;

// Writes a non-NULL fixed-size value of `kind` stored at `in` into row `row` of `out`.
// kCorruption for a BOOLEAN byte other than 0 or 1.
MAPSQL_ALWAYS_INLINE Status PutFixed(Vector &out, std::size_t row, StoredKind kind,
                                     const std::byte *in)
{
    switch (kind)
    {
    case StoredKind::kBoolean:
        if (std::to_integer<unsigned>(in[0]) > 1)
        {
            return Status(ErrorCode::kCorruption,
                          "the database file is damaged: a BOOLEAN is neither 0 nor 1");
        }
        out.SetInteger(row, std::to_integer<std::int64_t>(in[0]));
        return Status::Ok();
    case StoredKind::kInt16:
        out.SetInteger(row, static_cast<std::int16_t>(LoadLe<std::uint16_t>(in)));
        return Status::Ok();
    case StoredKind::kInt32:
        out.SetInteger(row, static_cast<std::int32_t>(LoadLe<std::uint32_t>(in)));
        return Status::Ok();
    case StoredKind::kInt64:
        out.SetInteger(row, LoadLeI64(in));
        return Status::Ok();
    case StoredKind::kFloat32:
        out.SetFloat(row, std::bit_cast<float>(LoadLe<std::uint32_t>(in)));
        return Status::Ok();
    case StoredKind::kFloat64:
        out.SetFloat(row, std::bit_cast<double>(LoadLe<std::uint64_t>(in)));
        return Status::Ok();
    case StoredKind::kBytes:
        break;
    }
    return Status(ErrorCode::kInternal, "PutFixed of variable-size bytes");
}

// Writes a stored value of `type` into row `row` of `out` (a vector of that type), reading its
// overflow chain if it has one: how scans fill their batches without making a Value per cell.
Status PutStored(Vector &out, std::size_t row, const LogicalType &type, const StoredField &field,
                 Pager &pager);

} // namespace mapsql
