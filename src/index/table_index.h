#pragma once

// A table's index, as the table keeps it up to date and the executor reads it: a B+tree
// (index/btree.h), a hash index (index/hash_index.h) or a zone map, over some of the table's
// columns. Table (catalog/database.h) calls Add and Remove for every row it writes, so an index
// always matches its table.
//
// B+tree and hash entries are the key columns' encoding (index/key.h); a B+tree's also end with
// the row ID, so entries are distinct even when keys aren't, and a key's rows come out in ID
// order. A zone map keeps, for each row group, the smallest and largest value of each of its
// columns (as encoded keys), stored in a small table of its own: (group BIGINT, bounds BLOB).

#include "common/casting.h"
#include "common/status.h"
#include "index/btree.h"
#include "index/hash_index.h"
#include "storage/pager.h"
#include "table/table_store.h"
#include "types/type.h"
#include "types/value.h"

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace mapsql
{

enum class IndexKind : std::uint8_t
{
    kBTree,
    kHash,
    kZoneMap,
};

// "btree", "hash", "zonemap", and back.
std::string_view IndexKindName(IndexKind kind) noexcept;
std::optional<IndexKind> IndexKindFromName(std::string_view name) noexcept;

struct IndexSchema
{
    std::string name;
    IndexKind kind = IndexKind::kBTree;
    bool unique = false;
    std::vector<std::uint32_t> columns = {}; // the table's columns, in key order
    std::vector<bool> descending = {};       // one per column; B+trees only
    std::string constraint = {};             // the PRIMARY KEY or UNIQUE it belongs to, if any

    bool operator==(const IndexSchema &) const = default;
};

// One end of a range of keys.
struct KeyBound
{
    Value value;
    bool inclusive = true;
};

class TableIndex
{
public:
    virtual ~TableIndex() = default;
    TableIndex(const TableIndex &) = delete;
    TableIndex &operator=(const TableIndex &) = delete;

    // A new, empty index over columns of `types` (the whole table's column types).
    static Result<std::unique_ptr<TableIndex>> Create(Pager &pager, IndexSchema schema,
                                                      std::vector<LogicalType> types,
                                                      std::uint32_t row_group_size);
    static Result<std::unique_ptr<TableIndex>> Open(Pager &pager, IndexSchema schema,
                                                    std::vector<LogicalType> types,
                                                    std::uint32_t row_group_size, PageId root);

    IndexKind Kind() const noexcept { return schema_.kind; }
    const IndexSchema &Schema() const noexcept { return schema_; }
    void SetColumns(std::vector<std::uint32_t> columns) { schema_.columns = std::move(columns); }
    virtual PageId Root() const noexcept = 0;

    // The longest key a row may have, and a DataError naming the index if `row`'s is longer.
    std::size_t MaxKeySize() const noexcept { return max_key_; }
    Status CheckKey(std::span<const Value> row) const;
    // The key columns' encoding for a whole row of the table.
    std::string KeyOf(std::span<const Value> row) const;
    // The same, appended to `key`.
    void AppendKeyOf(std::span<const Value> row, std::string &key) const;

    // Keeps the index up to date: the row was stored as `id`, or is going.
    virtual Status Add(std::span<const Value> row, RowId id) = 0;
    virtual Status Remove(std::span<const Value> row, RowId id) = 0;
    virtual Status Clear() = 0;
    virtual Status Drop() = 0;
    // Checks the index's own pages (a B+tree's order, depth and links; a hash index's buckets):
    // kCorruption with what is wrong. A zone map has nothing to check beyond its rows.
    virtual Status CheckStructure() { return Status::Ok(); }
    // Another connection committed, changing pages `changed` (sorted): reads again what this
    // object keeps of them. A B+tree keeps nothing it doesn't check before use.
    virtual Status Refresh(std::span<const PageId> changed)
    {
        static_cast<void>(changed);
        return Status::Ok();
    }

protected:
    TableIndex(Pager &pager, IndexSchema schema, std::vector<LogicalType> types,
               std::size_t max_key)
        : pager_(pager), schema_(std::move(schema)), types_(std::move(types)), max_key_(max_key)
    {
    }

    Pager &pager_;
    IndexSchema schema_;
    std::vector<LogicalType> types_;
    std::size_t max_key_;
};

class BTreeIndex final : public TableIndex
{
public:
    static bool classof(const TableIndex *index) noexcept
    {
        return index->Kind() == IndexKind::kBTree;
    }

    PageId Root() const noexcept override { return tree_.Root(); }
    Status Add(std::span<const Value> row, RowId id) override;
    // Add's entry made already: a row's KeyOf with its ID after it (AppendKeyRowId). Entries
    // added in key order go fastest (BTree::Insert appends them to the last leaf).
    Status AddEntry(std::string_view entry, RowId id)
    {
        return tree_.Insert(entry, id.Value()).GetStatus();
    }
    Status Remove(std::span<const Value> row, RowId id) override;
    Status Clear() override { return tree_.Clear(); }
    Status Drop() override { return tree_.Drop(); }
    Status CheckStructure() override { return tree_.Check().GetStatus(); }

    // The rows whose first `equal.size()` key columns equal `equal` and whose next column (if a
    // bound is given) is within the bounds, in key order. Values must have the columns' types.
    Result<std::vector<RowId>> Find(std::span<const Value> equal,
                                    const std::optional<KeyBound> &low = std::nullopt,
                                    const std::optional<KeyBound> &high = std::nullopt);
    // The same rows, appended to `rows`: a scan run again and again keeps one vector for them.
    // With `runs`, also appends the position in `rows` of each row whose key differs from the
    // one before it (rows of one key, which differ only in their IDs, are a run).
    Status FindInto(std::span<const Value> equal, const std::optional<KeyBound> &low,
                    const std::optional<KeyBound> &high, std::vector<RowId> &rows,
                    std::vector<std::uint32_t> *runs = nullptr);

    // Up to `count` more of those rows, in key order or (`backward`) from the end, appended to
    // `rows`: after the key in `resume` if it isn't empty, which then gets the last row's key.
    // True if there may be more (`count` were found).
    Result<bool> FindSome(std::span<const Value> equal, const std::optional<KeyBound> &low,
                          const std::optional<KeyBound> &high, bool backward, std::size_t count,
                          std::vector<RowId> &rows, std::string &resume);

private:
    friend class TableIndex;
    BTreeIndex(Pager &pager, IndexSchema schema, std::vector<LogicalType> types, BTree tree);

    BTree tree_;
};

class HashTableIndex final : public TableIndex
{
public:
    static bool classof(const TableIndex *index) noexcept
    {
        return index->Kind() == IndexKind::kHash;
    }

    PageId Root() const noexcept override { return hash_.Root(); }
    Status Add(std::span<const Value> row, RowId id) override;
    Status Remove(std::span<const Value> row, RowId id) override;
    Status Clear() override { return hash_.Clear(); }
    Status Drop() override { return hash_.Drop(); }
    Status CheckStructure() override { return hash_.Check().GetStatus(); }
    // Its header (the root, which every insert writes) and directory, when the root changed.
    Status Refresh(std::span<const PageId> changed) override;

    // The rows whose key columns (all of them) equal `values`, in ID order.
    Result<std::vector<RowId>> Find(std::span<const Value> values);

private:
    friend class TableIndex;
    HashTableIndex(Pager &pager, IndexSchema schema, std::vector<LogicalType> types,
                   HashIndex hash);

    HashIndex hash_;
};

class ZoneMapIndex final : public TableIndex
{
public:
    static bool classof(const TableIndex *index) noexcept
    {
        return index->Kind() == IndexKind::kZoneMap;
    }

    PageId Root() const noexcept override { return store_->Root(); }
    Status Add(std::span<const Value> row, RowId id) override;
    // Deleting rows never narrows a group's bounds: they stay correct, if looser.
    Status Remove(std::span<const Value>, RowId) override { return Status::Ok(); }
    Status Clear() override;
    Status Drop() override { return store_->Drop(); }
    // Every group's bounds: an UPDATE in place may have widened some without changing a root.
    Status Refresh(std::span<const PageId> changed) override;

    // Whether row group `group` may hold a row whose index column `column` (from 0) is within
    // the bounds. False for a group whose column is NULL in every row (NULL meets no bound).
    bool MayContain(std::uint32_t group, std::size_t column, const std::optional<KeyBound> &low,
                    const std::optional<KeyBound> &high) const;
    // A bound as MayContain compares it: the value's key, encoded once for a whole scan.
    struct EncodedBound
    {
        std::string key;
        bool inclusive = true;
        bool null = false; // a NULL bound, which no row meets
    };
    static std::optional<EncodedBound> Encode(const std::optional<KeyBound> &bound);
    // MayContain with bounds Encode made: what a scan asks of every row group.
    bool MayContain(std::uint32_t group, std::size_t column, const std::optional<EncodedBound> &low,
                    const std::optional<EncodedBound> &high) const;

private:
    friend class TableIndex;
    // A row group's bounds: per index column, the smallest and largest encoded value, if any.
    struct Zone
    {
        RowId row; // in store_
        std::vector<std::optional<std::pair<std::string, std::string>>> bounds;
    };

    ZoneMapIndex(Pager &pager, IndexSchema schema, std::vector<LogicalType> types,
                 std::uint32_t row_group_size, std::unique_ptr<TableStore> store);
    Status Load();
    Status Save(std::uint32_t group, Zone &zone);

    std::uint32_t row_group_size_;
    std::unique_ptr<TableStore> store_;
    std::map<std::uint32_t, Zone> zones_;
};

} // namespace mapsql
