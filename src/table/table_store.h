#pragma once

#include "common/status.h"
#include "common/strong_id.h"
#include "execution/vector.h"
#include "layout/layout.h"
#include "storage/pager.h"
#include "storage/record.h"
#include "table/column_page.h"
#include "table/stored_field.h"
#include "types/type.h"
#include "types/value.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

namespace mapsql
{

struct RowIdTag
{
};
// A row's place in its table: row group × row_group_size + position in the row group. Rows keep
// their ID until they are deleted. An update changes the row in place when it can (Replace), and
// otherwise deletes the old row and appends the new one, which gets a new ID.
using RowId = StrongId<RowIdTag, std::uint64_t>;

// The live rows of one row group, for some of the table's columns.
struct RowBatch
{
    std::vector<RowId> row_ids;
    std::vector<std::vector<Value>> columns; // one per requested column, a value per row
};

// What the live values of one column in one row group add up to, so that an aggregate over whole
// row groups can use them instead of the rows (AggregateOperator). Values are taken in row order:
// `min` and `max` are the first smallest and largest, as adding row by row keeps them, and for a
// column stored as integers `low` and `high` are the lowest and highest running sum (of the
// first value, the first two, ...), from which the overflow adding row by row would hit is known.
struct ColumnTotals
{
    std::uint64_t rows = 0;   // live rows
    std::uint64_t values = 0; // live non-NULL values
    Value min;                // NULL if there are no values
    Value max;
    bool nan = false;    // a REAL or DOUBLE value is NaN, which compares unlike others
    bool summed = false; // stored as integers and their running sums fit in 64 bits
    std::int64_t sum = 0;
    std::int64_t low = 0;
    std::int64_t high = 0;
};

// A table's rows, stored as its layout map says.
//
// The rows are split into row groups of layout.row_group_size rows. Each row group has a page
// (PageType::kRowGroup) recording its row count, its deleted rows and, for each column group,
// the first and last page of that group's block: a chain of row-format pages (records in slotted
// pages) or column-format pages (ColumnPage). The table's root page lists the row group pages,
// continued in directory pages when it fills up. docs/internals/storage.md has the byte layouts.
//
// Rows are only ever appended: deleting one sets its bit in the row group's delete bitmap.
//
// A failure in the middle of Append() leaves the table half-changed until the transaction rolls
// back (which replaces this object); until then the store refuses all further changes.
class TableStore
{
public:
    // Starts empty storage for rows of `types`, stored as `layout` says.
    // New stores write compact records where the page size allows (RecordVersionFor); `version`
    // chooses otherwise (tests make MapSQL 2.0's wide records with it).
    static Result<std::unique_ptr<TableStore>>
    Create(Pager &pager, std::vector<LogicalType> types, Layout layout,
           std::optional<RecordVersion> version = std::nullopt);
    static RecordVersion RecordVersionFor(std::uint32_t page_size) noexcept;
    // How this table's row-format records are written: kWide for a table MapSQL 2.0 made, until
    // VACUUM (or ALTER TABLE ... SET LAYOUT) writes it again.
    RecordVersion GetRecordVersion() const noexcept { return record_version_; }
    // Opens the storage whose root page is `root`.
    static Result<std::unique_ptr<TableStore>> Open(Pager &pager, PageId root,
                                                    std::vector<LogicalType> types, Layout layout);
    // Checks that rows of `types` stored as `layout` fit in pages of `page_size` bytes:
    // kInvalidArgument if they don't.
    static Status CheckLayoutFits(std::span<const LogicalType> types, const Layout &layout,
                                  std::uint32_t page_size);

    TableStore(const TableStore &) = delete;
    TableStore &operator=(const TableStore &) = delete;

    PageId Root() const noexcept { return root_; }
    const Layout &GetLayout() const noexcept { return layout_; }
    const std::vector<LogicalType> &Types() const noexcept { return types_; }
    std::uint64_t LiveRowCount() const noexcept { return live_rows_; }
    std::uint32_t RowGroupCount() const noexcept
    {
        return static_cast<std::uint32_t>(row_groups_.size());
    }

    // Appends a row: one value per column, each IsStorableAs() its column's type.
    Result<RowId> Append(std::span<const Value> row);
    // Deletes a live row: kNotFound if there is none with that ID.
    Status Delete(RowId id);
    // Deletes these live rows, writing each row group's bitmap once per run of its rows: what
    // Delete does row by row. kNotFound (with the rows before it deleted) for one that isn't live.
    Status DeleteMany(std::span<const RowId> ids);
    Result<bool> IsLive(RowId id);
    // Whether `column` is stored in a row-format group (its rows' records hold it), rather than in
    // column pages.
    bool InRowFormat(std::uint32_t column) const noexcept
    {
        return layout_.groups[places_[column].group].format == GroupFormat::kRow;
    }
    // How many columns share `column`'s group: 1 for the column layout, every column for row
    // and PAX, whose pages each hold all of a group's columns.
    std::size_t GroupWidth(std::uint32_t column) const noexcept
    {
        return layout_.groups[places_[column].group].columns.size();
    }
    // Changes a live row's values in place, the row keeping its ID: `row` is the whole new row and
    // `changed` the columns whose values differ from the stored ones. False, changing nothing,
    // when it can't be done in place: a row-format group's new record doesn't fit its page, or a
    // changed column of a column-format group is variable-size or dictionary-encoded; then the
    // caller deletes the row and appends the new one.
    Result<bool> Replace(RowId id, std::span<const Value> row,
                         std::span<const std::uint32_t> changed);
    // The listed columns of a live row, in the order listed.
    Status Get(RowId id, std::span<const std::uint32_t> columns, std::vector<Value> &out);
    // The listed columns of the live rows `ids` (in any order), straight into vectors: `out[k]`
    // (a vector of column `columns[k]`'s type) gets that column of ids[i] as its row i. Rows that
    // follow each other on a page (as a range of keys usually does) are read from it without
    // finding it again, and each row group's delete bitmap is read once. kNotFound for an ID
    // that isn't live. This is how scans through an index read.
    Status GetInto(std::span<const RowId> ids, std::span<const std::uint32_t> columns,
                   std::span<Vector *const> out);
    // The listed columns of the live rows of row group `index`.
    Status ReadRowGroup(std::uint32_t index, std::span<const std::uint32_t> columns, RowBatch &out);
    // The same, straight into vectors: `out[k]` (a vector of column `columns[k]`'s type) gets
    // that column of the live rows, and `row_ids` their IDs. This is how scans read: no Value
    // is made for a cell.
    Status ReadRowGroupInto(std::uint32_t index, std::span<const std::uint32_t> columns,
                            std::span<Vector *const> out, std::vector<RowId> &row_ids);
    // Column `column`'s totals in row group `index`: read once, then kept until the row group
    // changes (a row added or deleted).
    Result<ColumnTotals> Totals(std::uint32_t index, std::uint32_t column);
    // Calls `visit` with each live row's ID and listed columns, in ID order, stopping at the
    // first error it returns.
    Status Scan(std::span<const std::uint32_t> columns,
                const std::function<Status(RowId, std::span<const Value>)> &visit);

    // Another connection committed: forgets what this store kept that a commit may have made
    // out of date (totals, tails), and with `root_changed` (rows added or deleted, the root
    // page among those changed) reads its row groups again. The store stays the same object.
    Status Refresh(bool root_changed);
    // A store of the catalog's: a transaction that changes it raises the file's schema counter
    // (Pager::NoteCatalogChange), so other connections reload their catalogs.
    void MarkCatalog() noexcept { catalog_ = true; }
    // Whether a change failed half-way, leaving what the store keeps in memory unreliable: it
    // refuses changes until the catalog is loaded again.
    bool Broken() const noexcept { return !broken_.IsOk(); }

    // Deletes every row and frees their pages; the root page stays.
    Status Truncate();
    // Frees every page, the root included. The store must not be used afterwards.
    Status Drop();

private:
    struct Place
    {
        std::uint32_t group;
        std::uint32_t index; // within the group
    };
    struct RowGroupInfo
    {
        std::uint32_t rows = 0;
        std::uint32_t deleted = 0;
        PageId bitmap;
        std::vector<PageId> first; // per column group
        std::vector<PageId> last;
    };

    TableStore(Pager &pager, std::vector<LogicalType> types, Layout layout, RecordVersion version);

    Result<RowGroupInfo> ReadInfo(PageId page);
    // The same into `info`, reusing its vectors' memory.
    Status ReadInfoInto(PageId page, RowGroupInfo &info);
    Status WriteInfo(PageId page, const RowGroupInfo &info);
    Status StartRowGroup();
    Status AppendToGroups(std::span<const Value> row);
    Status AppendRecord(std::uint32_t group, std::span<const Value> values, PageId &first,
                        PageId &last);
    Status AppendColumnRow(std::uint32_t group, std::span<const Value> values, PageId &first,
                           PageId &last);
    Result<StoredValue> Store(const Value &value, const LogicalType &type);
    // The same into `stored`, keeping its memory.
    Status StoreInto(const Value &value, const LogicalType &type, StoredValue &stored);
    Status UpdateRoot(std::int64_t live_delta, bool count_row_group);
    Result<std::vector<bool>> ReadDeleted(const RowGroupInfo &info);
    // Calls visit(row in row group, page values) for each row of `group`'s block, decoding the
    // group's columns listed in `indexes`.
    Status ReadBlock(const RowGroupInfo &info, std::uint32_t group,
                     std::span<const std::uint32_t> indexes,
                     const std::function<void(std::uint32_t, std::vector<Value> &)> &visit);
    Status FreeRowGroup(PageId page);
    // Where each page of a block's chain starts, in rows, so Get finds a row's page without
    // reading the pages before it. Kept only for row groups that are done (rows are only ever
    // appended, to the last one), so a directory never goes stale.
    struct BlockDirectory
    {
        std::vector<std::uint32_t> first_rows;
        std::vector<PageId> pages;
    };
    Result<const BlockDirectory *> DirectoryFor(std::uint32_t row_group, const RowGroupInfo &info,
                                                std::uint32_t group);
    // The page of group `group`'s block that holds row `target` of row group `row_group`, and
    // the row's place in it (a slot, or a row of a column page).
    struct Located
    {
        PageId page;
        std::uint32_t offset = 0;
    };
    Result<Located> Locate(std::uint32_t row_group, const RowGroupInfo &info, std::uint32_t group,
                           std::uint32_t target);
    Status FreeDirectories(bool keep_root);
    Status CheckUsable() const;
    std::size_t MaxRecordSize(std::uint32_t group) const;
    std::size_t LargestInlineValue() const;

    Pager &pager_;
    std::vector<LogicalType> types_;
    Layout layout_;
    std::vector<Place> places_;                // per table column
    std::vector<RecordFormat> record_formats_; // per column group
    RecordVersion record_version_;
    std::vector<std::vector<LogicalType>> group_types_;
    std::vector<std::vector<Encoding>> group_encodings_;

    // Reads the root page and the directory: the row groups, the live rows, the last group's.
    Status ReadDirectory();
    // CheckUsable, at the start of every change, which notes a catalog's change.
    Status StartChange();

    bool catalog_ = false;
    PageId root_;
    std::vector<PageId> row_groups_;
    PageId last_directory_;
    std::uint32_t last_directory_count_ = 0;
    std::uint64_t live_rows_ = 0;
    std::uint32_t last_rows_ = 0; // rows in the last row group
    // The last page of each column-format group's block in the last row group, once loaded.
    std::vector<std::optional<ColumnPage>> tails_;
    std::unordered_map<std::uint64_t, BlockDirectory> directories_; // by row group × groups + group
    // Totals by row group × columns + column, with the row and deleted counts they were made at.
    struct KeptTotals
    {
        std::uint32_t rows = 0;
        std::uint32_t deleted = 0;
        ColumnTotals totals;
    };
    std::unordered_map<std::uint64_t, KeptTotals> totals_;
    std::vector<bool> whole_row_group_; // per column group: it holds every column, in order
    std::vector<std::byte> encoded_;    // AppendRecord's, kept between appends
    // GetInto's plan per column group for the columns it was last asked for, which a scan asks
    // for again on every run, and the row group it reads: kept so a lookup allocates none of it.
    struct FetchGroup
    {
        std::vector<std::size_t> targets; // positions in GetInto's `columns`
        std::vector<StoredKind> kinds;
        bool row_format = true;
        std::optional<ReadGuard> page; // released before GetInto returns
        std::uint32_t first = 0;       // the row group's row the page starts at
        std::uint32_t rows = 0;
    };
    std::vector<std::uint32_t> fetch_columns_;
    std::vector<FetchGroup> fetch_groups_;
    RowGroupInfo fetch_info_;
    RowGroupInfo live_info_; // IsLive's
    // Replace's, for the same reason: what it reads and the records it makes.
    struct NewRecord
    {
        std::uint32_t group = 0;
        Located at;
        std::vector<std::byte> record;
    };
    // Appends', the same way.
    RowGroupInfo append_info_;
    std::vector<Value> append_copied_;
    std::vector<StoredValue> append_stored_;
    RowGroupInfo replace_info_;
    std::vector<bool> replace_touched_;
    std::vector<Value> replace_values_;
    std::vector<NewRecord> replace_records_;
    std::vector<std::byte> replace_old_;
    Status broken_;
};

} // namespace mapsql
