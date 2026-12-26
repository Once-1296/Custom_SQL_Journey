#include "table/stored_field.h"

#include "storage/overflow.h"

#include <string>
#include <vector>

namespace mapsql
{

StoredKind StoredKindOf(const LogicalType &type) noexcept
{
    switch (type.Id())
    {
    case TypeId::kBoolean:
        return StoredKind::kBoolean;
    case TypeId::kSmallInt:
        return StoredKind::kInt16;
    case TypeId::kInteger:
    case TypeId::kDate:
        return StoredKind::kInt32;
    case TypeId::kReal:
        return StoredKind::kFloat32;
    case TypeId::kDouble:
        return StoredKind::kFloat64;
    case TypeId::kText:
    case TypeId::kVarchar:
    case TypeId::kBlob:
        return StoredKind::kBytes;
    default:
        return StoredKind::kInt64; // BIGINT, DECIMAL, TIME, TIMESTAMP
    }
}

Status PutStored(Vector &out, std::size_t row, const LogicalType &type, const StoredField &field,
                 Pager &pager)
{
    if (field.null)
    {
        out.SetNull(row);
        return Status::Ok();
    }
    const StoredKind kind = StoredKindOf(type);
    if (kind != StoredKind::kBytes)
    {
        return PutFixed(out, row, kind, field.bytes.data());
    }
    if (!field.overflow)
    {
        out.AssignString(row, std::string_view(reinterpret_cast<const char *>(field.bytes.data()),
                                               field.bytes.size()));
        return Status::Ok();
    }
    const OverflowRef ref = LoadOverflowRef(field.bytes.data());
    if (ref.length > kMaxValueSize)
    {
        return DamagedFile("a value is larger than any MapSQL stores");
    }
    MAPSQL_ASSIGN_OR_RETURN(const std::vector<std::byte> bytes,
                            ReadOverflow(pager, ref.first, ref.length));
    out.AssignString(row,
                     std::string_view(reinterpret_cast<const char *>(bytes.data()), bytes.size()));
    return Status::Ok();
}

} // namespace mapsql
