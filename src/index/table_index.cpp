#include "index/table_index.h"

#include "common/hot.h"
#include "index/key.h"
#include "layout/layout.h"

#include <algorithm>

namespace mapsql
{
namespace
{

std::vector<LogicalType> ZoneStoreTypes()
{
    return {LogicalType::BigInt(), LogicalType::Blob()};
}

void AppendLength(std::string &out, std::size_t size)
{
    for (int i = 0; i < 4; ++i)
    {
        out += static_cast<char>(static_cast<std::uint8_t>(size >> (8 * i)));
    }
}

// Reads a 4-byte length and that many bytes from `in` at `at`; false if they run past the end.
bool ReadZonePart(std::string_view in, std::size_t &at, std::string &out)
{
    if (in.size() - at < 4)
    {
        return false;
    }
    std::size_t size = 0;
    for (std::size_t i = 0; i < 4; ++i)
    {
        size |= std::size_t{static_cast<unsigned char>(in[at + i])} << (8 * i);
    }
    at += 4;
    if (in.size() - at < size)
    {
        return false;
    }
    out.assign(in.substr(at, size));
    at += size;
    return true;
}

std::string SingleKey(const Value &value)
{
    std::string key;
    AppendKeyPart(key, value);
    return key;
}

} // namespace

std::string_view IndexKindName(IndexKind kind) noexcept
{
    switch (kind)
    {
    case IndexKind::kBTree:
        return "btree";
    case IndexKind::kHash:
        return "hash";
    case IndexKind::kZoneMap:
        return "zonemap";
    }
    return "btree";
}

std::optional<IndexKind> IndexKindFromName(std::string_view name) noexcept
{
    if (name == "btree")
    {
        return IndexKind::kBTree;
    }
    if (name == "hash")
    {
        return IndexKind::kHash;
    }
    if (name == "zonemap")
    {
        return IndexKind::kZoneMap;
    }
    return std::nullopt;
}

Result<std::unique_ptr<TableIndex>> TableIndex::Create(Pager &pager, IndexSchema schema,
                                                       std::vector<LogicalType> types,
                                                       std::uint32_t row_group_size)
{
    switch (schema.kind)
    {
    case IndexKind::kBTree:
    {
        // Every entry's key ends with its row ID (AppendKeyRowId), its value.
        MAPSQL_ASSIGN_OR_RETURN(BTree tree, BTree::Create(pager, true));
        return std::unique_ptr<TableIndex>(
            new BTreeIndex(pager, std::move(schema), std::move(types), tree));
    }
    case IndexKind::kHash:
    {
        MAPSQL_ASSIGN_OR_RETURN(HashIndex hash, HashIndex::Create(pager));
        return std::unique_ptr<TableIndex>(
            new HashTableIndex(pager, std::move(schema), std::move(types), std::move(hash)));
    }
    case IndexKind::kZoneMap:
    {
        MAPSQL_ASSIGN_OR_RETURN(std::unique_ptr<TableStore> store,
                                TableStore::Create(pager, ZoneStoreTypes(), RowLayout(2)));
        return std::unique_ptr<TableIndex>(new ZoneMapIndex(
            pager, std::move(schema), std::move(types), row_group_size, std::move(store)));
    }
    }
    return Status(ErrorCode::kInternal, "an index of an unknown kind");
}

Result<std::unique_ptr<TableIndex>> TableIndex::Open(Pager &pager, IndexSchema schema,
                                                     std::vector<LogicalType> types,
                                                     std::uint32_t row_group_size, PageId root)
{
    switch (schema.kind)
    {
    case IndexKind::kBTree:
    {
        MAPSQL_ASSIGN_OR_RETURN(BTree tree, BTree::Open(pager, root));
        return std::unique_ptr<TableIndex>(
            new BTreeIndex(pager, std::move(schema), std::move(types), tree));
    }
    case IndexKind::kHash:
    {
        MAPSQL_ASSIGN_OR_RETURN(HashIndex hash, HashIndex::Open(pager, root));
        return std::unique_ptr<TableIndex>(
            new HashTableIndex(pager, std::move(schema), std::move(types), std::move(hash)));
    }
    case IndexKind::kZoneMap:
    {
        MAPSQL_ASSIGN_OR_RETURN(std::unique_ptr<TableStore> store,
                                TableStore::Open(pager, root, ZoneStoreTypes(), RowLayout(2)));
        std::unique_ptr<ZoneMapIndex> index(new ZoneMapIndex(
            pager, std::move(schema), std::move(types), row_group_size, std::move(store)));
        MAPSQL_RETURN_IF_ERROR(index->Load());
        return std::unique_ptr<TableIndex>(std::move(index));
    }
    }
    return Status(ErrorCode::kInternal, "an index of an unknown kind");
}

std::string TableIndex::KeyOf(std::span<const Value> row) const
{
    std::string key;
    AppendKeyOf(row, key);
    return key;
}

void TableIndex::AppendKeyOf(std::span<const Value> row, std::string &key) const
{
    for (std::size_t i = 0; i < schema_.columns.size(); ++i)
    {
        const bool descending = i < schema_.descending.size() && schema_.descending[i];
        AppendKeyPart(key, row[schema_.columns[i]], descending);
    }
}

Status TableIndex::CheckKey(std::span<const Value> row) const
{
    if (schema_.kind == IndexKind::kZoneMap)
    {
        return Status::Ok();
    }
    const std::size_t size = KeyOf(row).size();
    if (size > max_key_)
    {
        return Status(ErrorCode::kDataError,
                      "the key of the index " + schema_.name + " would be " + std::to_string(size) +
                          " bytes; with this database's page size a key " + "can be at most " +
                          std::to_string(max_key_) + " bytes");
    }
    return Status::Ok();
}

// ----- B+tree ---------------------------------------------------------------------------------

namespace
{

// The range of encoded keys [start, stop) a B+tree index's search reads; false when no key can
// be in it. Inlined: it is most of an index lookup's own work.
MAPSQL_ALWAYS_INLINE bool KeyRange(const IndexSchema &schema_, std::span<const Value> equal,
                                   const std::optional<KeyBound> &low,
                                   const std::optional<KeyBound> &high, std::string &start,
                                   std::optional<std::string> &stop)
{
    // NULL equals nothing and bounds nothing.
    for (const Value &value : equal)
    {
        if (value.IsNull())
        {
            return false;
        }
    }
    if ((low && low->value.IsNull()) || (high && high->value.IsNull()))
    {
        return false;
    }
    const auto descending = [&](std::size_t i)
    { return i < schema_.descending.size() && schema_.descending[i]; };
    // The range in encoded keys: from `start` (or the first key after every key starting with it,
    // when exclusive) up to `stop` (or just past every key starting with it, when inclusive).
    // Without bounds, the equal columns' prefix is the start (built in place: most lookups).
    start.clear();
    for (std::size_t i = 0; i < equal.size(); ++i)
    {
        AppendKeyPart(start, equal[i], descending(i));
    }
    bool start_inclusive = true;
    stop = PrefixEnd(start);
    bool stop_inclusive = false;
    if (low || high)
    {
        const std::string prefix = start;
        const std::size_t next = equal.size();
        const auto encoded = [&](const KeyBound &bound)
        {
            std::string key = prefix;
            AppendKeyPart(key, bound.value, descending(next));
            return key;
        };
        // A descending column reverses the order, so the value bounds swap ends. Either way the
        // range must leave out NULL, which sorts first (0x00) ascending and last (0xFF) descending.
        const std::optional<KeyBound> &first = descending(next) ? high : low;
        const std::optional<KeyBound> &last = descending(next) ? low : high;
        if (first)
        {
            start = encoded(*first);
            start_inclusive = first->inclusive;
        }
        else if (!descending(next))
        {
            start = prefix + '\x01';
        }
        if (last)
        {
            stop = encoded(*last);
            stop_inclusive = last->inclusive;
        }
        else if (descending(next))
        {
            stop = prefix + '\xff';
        }
    }
    if (!start_inclusive)
    {
        const std::optional<std::string> after = PrefixEnd(start);
        if (!after)
        {
            return false;
        }
        start = *after;
    }
    if (stop && stop_inclusive)
    {
        stop = PrefixEnd(*stop);
    }
    return true;
}

} // namespace

BTreeIndex::BTreeIndex(Pager &pager, IndexSchema schema, std::vector<LogicalType> types, BTree tree)
    : TableIndex(pager, std::move(schema), std::move(types),
                 BTree::MaxKeySize(pager.PageSize()) - 8),
      tree_(tree)
{
}

Status BTreeIndex::Add(std::span<const Value> row, RowId id)
{
    std::string key = KeyOf(row);
    AppendKeyRowId(key, id.Value());
    return tree_.Insert(key, id.Value()).GetStatus();
}

Status BTreeIndex::Remove(std::span<const Value> row, RowId id)
{
    std::string key = KeyOf(row);
    AppendKeyRowId(key, id.Value());
    return tree_.Erase(key).GetStatus();
}

Result<std::vector<RowId>> BTreeIndex::Find(std::span<const Value> equal,
                                            const std::optional<KeyBound> &low,
                                            const std::optional<KeyBound> &high)
{
    std::vector<RowId> rows;
    MAPSQL_RETURN_IF_ERROR(FindInto(equal, low, high, rows));
    return rows;
}

Status BTreeIndex::FindInto(std::span<const Value> equal, const std::optional<KeyBound> &low,
                            const std::optional<KeyBound> &high, std::vector<RowId> &rows,
                            std::vector<std::uint32_t> *runs)
{
    std::string start;
    std::optional<std::string> stop;
    if (!KeyRange(schema_, equal, low, high, start, stop))
    {
        return Status::Ok();
    }
    const std::optional<std::string_view> until =
        stop ? std::optional<std::string_view>(*stop) : std::nullopt;
    if (runs == nullptr)
    {
        return tree_.VisitRange(start, until,
                                [&](std::uint64_t value) { rows.push_back(RowId(value)); });
    }
    std::string last; // the key of the run so far, without its row ID
    bool first = true;
    const auto visit = [&](std::string_view key, std::uint64_t value)
    {
        const std::string_view values = key.substr(0, key.size() >= 8 ? key.size() - 8 : 0);
        if (first || values != last)
        {
            runs->push_back(static_cast<std::uint32_t>(rows.size()));
            last.assign(values);
            first = false;
        }
        rows.push_back(RowId(value));
    };
    return tree_.VisitRangeWithKeys(start, until, visit);
}

Result<bool> BTreeIndex::FindSome(std::span<const Value> equal, const std::optional<KeyBound> &low,
                                  const std::optional<KeyBound> &high, bool backward,
                                  std::size_t count, std::vector<RowId> &rows, std::string &resume)
{
    struct
    {
        std::string start;
        std::optional<std::string> stop;
    } keys;
    if (count == 0 || !KeyRange(schema_, equal, low, high, keys.start, keys.stop))
    {
        return false;
    }
    const auto *range = &keys;
    std::size_t found = 0;
    const auto visit = [&](std::string_view key, std::uint64_t value)
    {
        rows.push_back(RowId(value));
        if (++found == count)
        {
            resume.assign(key);
            return false;
        }
        return true;
    };
    // Each entry's key is unique (it ends with the row ID): the next call starts just after it
    // (forwards, at the key followed by a zero byte) or just before it (backwards).
    if (backward)
    {
        const std::optional<std::string_view> stop =
            !resume.empty() ? std::optional<std::string_view>(resume)
            : range->stop   ? std::optional<std::string_view>(*range->stop)
                            : std::nullopt;
        const std::string upper = stop ? std::string(*stop) : std::string();
        MAPSQL_RETURN_IF_ERROR(tree_.VisitRangeBackward(
            range->start, stop ? std::optional<std::string_view>(upper) : std::nullopt, visit));
    }
    else
    {
        const std::string start = !resume.empty() ? resume + '\0' : range->start;
        MAPSQL_RETURN_IF_ERROR(tree_.VisitRangeUntil(
            start, range->stop ? std::optional<std::string_view>(*range->stop) : std::nullopt,
            visit));
    }
    return found == count;
}

// ----- Hash -----------------------------------------------------------------------------------

HashTableIndex::HashTableIndex(Pager &pager, IndexSchema schema, std::vector<LogicalType> types,
                               HashIndex hash)
    : TableIndex(pager, std::move(schema), std::move(types),
                 HashIndex::MaxKeySize(pager.PageSize())),
      hash_(std::move(hash))
{
}

Status HashTableIndex::Add(std::span<const Value> row, RowId id)
{
    return hash_.Insert(KeyOf(row), id.Value()).GetStatus();
}

Status HashTableIndex::Remove(std::span<const Value> row, RowId id)
{
    return hash_.Erase(KeyOf(row), id.Value()).GetStatus();
}

Result<std::vector<RowId>> HashTableIndex::Find(std::span<const Value> values)
{
    std::vector<RowId> rows;
    for (const Value &value : values)
    {
        if (value.IsNull())
        {
            return rows;
        }
    }
    const std::string key = EncodeKey(values);
    MAPSQL_ASSIGN_OR_RETURN(std::vector<std::uint64_t> found, hash_.Find(key));
    std::sort(found.begin(), found.end());
    for (const std::uint64_t id : found)
    {
        rows.push_back(RowId(id));
    }
    return rows;
}

// ----- Zone map -------------------------------------------------------------------------------

ZoneMapIndex::ZoneMapIndex(Pager &pager, IndexSchema schema, std::vector<LogicalType> types,
                           std::uint32_t row_group_size, std::unique_ptr<TableStore> store)
    : TableIndex(pager, std::move(schema), std::move(types), SIZE_MAX),
      row_group_size_(row_group_size), store_(std::move(store))
{
}

Status HashTableIndex::Refresh(std::span<const PageId> changed)
{
    if (!std::binary_search(changed.begin(), changed.end(), hash_.Root()))
    {
        return Status::Ok();
    }
    MAPSQL_ASSIGN_OR_RETURN(hash_, HashIndex::Open(pager_, hash_.Root()));
    return Status::Ok();
}

Status ZoneMapIndex::Refresh(std::span<const PageId> changed)
{
    MAPSQL_RETURN_IF_ERROR(
        store_->Refresh(std::binary_search(changed.begin(), changed.end(), store_->Root())));
    zones_.clear();
    return Load();
}

Status ZoneMapIndex::Load()
{
    const std::size_t columns = schema_.columns.size();
    const std::uint32_t both[] = {0, 1};
    return store_->Scan(
        both,
        [&](RowId row, std::span<const Value> values) -> Status
        {
            if (values[0].IsNull() || values[1].IsNull())
            {
                return DamagedFile("a zone map has a row without its group or bounds");
            }
            Zone zone{row,
                      std::vector<std::optional<std::pair<std::string, std::string>>>(columns)};
            const std::string_view bytes = values[1].GetBytes();
            std::size_t at = 0;
            for (std::size_t i = 0; i < columns; ++i)
            {
                if (at >= bytes.size())
                {
                    return DamagedFile("a zone map's bounds are cut short");
                }
                if (bytes[at++] == 0)
                {
                    continue;
                }
                std::pair<std::string, std::string> bound;
                if (!ReadZonePart(bytes, at, bound.first) || !ReadZonePart(bytes, at, bound.second))
                {
                    return DamagedFile("a zone map's bounds are cut short");
                }
                zone.bounds[i] = std::move(bound);
            }
            zones_[static_cast<std::uint32_t>(values[0].GetInteger())] = std::move(zone);
            return Status::Ok();
        });
}

Status ZoneMapIndex::Save(std::uint32_t group, Zone &zone)
{
    std::string bytes;
    for (const auto &bound : zone.bounds)
    {
        bytes += bound ? '\x01' : '\x00';
        if (bound)
        {
            AppendLength(bytes, bound->first.size());
            bytes += bound->first;
            AppendLength(bytes, bound->second.size());
            bytes += bound->second;
        }
    }
    const std::vector<Value> row = {Value::BigInt(group), Value::Blob(std::move(bytes))};
    MAPSQL_ASSIGN_OR_RETURN(const RowId saved, store_->Append(row));
    if (zone.row.IsValid())
    {
        MAPSQL_RETURN_IF_ERROR(store_->Delete(zone.row));
    }
    zone.row = saved;
    return Status::Ok();
}

Status ZoneMapIndex::Add(std::span<const Value> row, RowId id)
{
    const auto group = static_cast<std::uint32_t>(id.Value() / row_group_size_);
    auto [found, added] = zones_.try_emplace(group);
    Zone &zone = found->second;
    if (added)
    {
        zone.bounds.resize(schema_.columns.size());
    }
    bool changed = added;
    for (std::size_t i = 0; i < schema_.columns.size(); ++i)
    {
        const Value &value = row[schema_.columns[i]];
        if (value.IsNull())
        {
            continue;
        }
        std::string key = SingleKey(value);
        auto &bound = zone.bounds[i];
        if (!bound)
        {
            bound = std::pair{key, key};
            changed = true;
        }
        else if (key < bound->first)
        {
            bound->first = std::move(key);
            changed = true;
        }
        else if (bound->second < key)
        {
            bound->second = std::move(key);
            changed = true;
        }
    }
    return changed ? Save(group, zone) : Status::Ok();
}

Status ZoneMapIndex::Clear()
{
    zones_.clear();
    return store_->Truncate();
}

std::optional<ZoneMapIndex::EncodedBound> ZoneMapIndex::Encode(const std::optional<KeyBound> &bound)
{
    if (!bound)
    {
        return std::nullopt;
    }
    if (bound->value.IsNull())
    {
        return EncodedBound{{}, bound->inclusive, true};
    }
    return EncodedBound{SingleKey(bound->value), bound->inclusive, false};
}

bool ZoneMapIndex::MayContain(std::uint32_t group, std::size_t column,
                              const std::optional<EncodedBound> &low,
                              const std::optional<EncodedBound> &high) const
{
    const auto found = zones_.find(group);
    if (found == zones_.end())
    {
        return true; // nothing known about it
    }
    const auto &bound = found->second.bounds[column];
    if (!bound || (low && low->null) || (high && high->null))
    {
        return false;
    }
    if (low && (bound->second < low->key || (bound->second == low->key && !low->inclusive)))
    {
        return false;
    }
    return !(high && (high->key < bound->first || (bound->first == high->key && !high->inclusive)));
}

bool ZoneMapIndex::MayContain(std::uint32_t group, std::size_t column,
                              const std::optional<KeyBound> &low,
                              const std::optional<KeyBound> &high) const
{
    const auto found = zones_.find(group);
    if (found == zones_.end())
    {
        return true; // nothing known about it
    }
    const auto &bound = found->second.bounds[column];
    if (!bound || (low && low->value.IsNull()) || (high && high->value.IsNull()))
    {
        return false;
    }
    if (low)
    {
        const std::string key = SingleKey(low->value);
        if (bound->second < key || (bound->second == key && !low->inclusive))
        {
            return false;
        }
    }
    if (high)
    {
        const std::string key = SingleKey(high->value);
        if (key < bound->first || (bound->first == key && !high->inclusive))
        {
            return false;
        }
    }
    return true;
}

} // namespace mapsql
