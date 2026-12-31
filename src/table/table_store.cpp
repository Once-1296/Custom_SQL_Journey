#include "table/table_store.h"

#include "common/checked_math.h"
#include "common/endian.h"
#include "storage/overflow.h"
#include "storage/slotted_page.h"
#include "storage/value_codec.h"
#include "table/stored_field.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <limits>
#include <optional>
#include <string>
#include <utility>

namespace mapsql
{
namespace
{

// The root page and the directory pages that continue it.
constexpr std::size_t kTablePageNextOffset = 16;
constexpr std::size_t kCountOffset = 20;
constexpr std::size_t kRowGroupCountOffset = 24; // root only
constexpr std::size_t kLastDirectoryOffset = 28; // root only
constexpr std::size_t kLiveRowsOffset = 32;      // root only
// The root page's header keeps the table's RecordVersion in its first reserved byte, 0 (wide,
// as MapSQL 2.0 left it) in older files.
constexpr std::size_t kRecordVersionOffset = 13;
constexpr std::size_t kRootEntries = 40;
constexpr std::size_t kDirectoryEntries = 24;

// A row group page.
constexpr std::size_t kTablePageRowsOffset = 16;
constexpr std::size_t kDeletedOffset = 20;
constexpr std::size_t kBitmapOffset = 24;
constexpr std::size_t kGroupCountOffset = 28;
constexpr std::size_t kBlocksOffset = 32;

constexpr std::size_t kColumnNextOffset = 16; // in a column page
constexpr std::size_t kColumnRowsOffset = 20;

Status NoSuchRow(RowId id)
{
    return Status(ErrorCode::kNotFound, "there is no row " + std::to_string(id.Value()));
}

std::size_t BitmapBytes(std::uint32_t rows)
{
    return (std::size_t{rows} + 7) / 8;
}

bool BitAt(std::span<const std::byte> bits, std::size_t i)
{
    return (std::to_integer<unsigned>(bits[i / 8]) >> (i % 8) & 1) != 0;
}

} // namespace

RecordVersion TableStore::RecordVersionFor(std::uint32_t page_size) noexcept
{
    // A compact entry's u16 offset and length (less its overflow bit) reach 32 KiB.
    return page_size <= 32768 ? RecordVersion::kCompact : RecordVersion::kWide;
}

TableStore::TableStore(Pager &pager, std::vector<LogicalType> types, Layout layout,
                       RecordVersion version)
    : pager_(pager), types_(std::move(types)), layout_(std::move(layout)), places_(types_.size()),
      record_version_(version)
{
    for (std::uint32_t g = 0; g < layout_.groups.size(); ++g)
    {
        std::vector<LogicalType> group_types;
        std::vector<Encoding> group_encodings;
        const std::vector<std::uint32_t> &columns = layout_.groups[g].columns;
        for (std::uint32_t i = 0; i < columns.size(); ++i)
        {
            places_[columns[i]] = {g, i};
            group_types.push_back(types_[columns[i]]);
            group_encodings.push_back(layout_.encodings[columns[i]]);
        }
        record_formats_.emplace_back(group_types, version);
        group_types_.push_back(std::move(group_types));
        group_encodings_.push_back(std::move(group_encodings));
        bool whole = columns.size() == types_.size();
        for (std::uint32_t i = 0; i < columns.size() && whole; ++i)
        {
            whole = columns[i] == i;
        }
        whole_row_group_.push_back(whole);
    }
    tails_.resize(layout_.groups.size());
}

Status TableStore::CheckLayoutFits(std::span<const LogicalType> types, const Layout &layout,
                                   std::uint32_t page_size)
{
    const std::size_t max_groups = (page_size - kBlocksOffset) / 8;
    if (layout.groups.size() > max_groups)
    {
        return Status(ErrorCode::kInvalidArgument,
                      "invalid layout: it has " + std::to_string(layout.groups.size()) +
                          " column groups, but with " + std::to_string(page_size) +
                          "-byte pages a table can have at most " + std::to_string(max_groups));
    }
    for (std::size_t g = 0; g < layout.groups.size(); ++g)
    {
        std::vector<LogicalType> group_types;
        std::vector<Encoding> encodings;
        for (const std::uint32_t column : layout.groups[g].columns)
        {
            group_types.push_back(types[column]);
            encodings.push_back(layout.encodings[column]);
        }
        const std::size_t need =
            layout.groups[g].format == GroupFormat::kRow
                ? RecordFormat(group_types, RecordVersionFor(page_size)).MinimumSize()
                : ColumnPage::OneRowSize(group_types, encodings);
        const std::size_t room = layout.groups[g].format == GroupFormat::kRow
                                     ? SlottedPageView::MaxCellSize(page_size)
                                     : page_size;
        if (need > room)
        {
            return Status(ErrorCode::kInvalidArgument,
                          "invalid layout: a row of column group " + std::to_string(g) +
                              " takes at least " + std::to_string(need) +
                              " bytes, more than a page of " + std::to_string(page_size) +
                              " bytes holds; split the group or use a bigger page size");
        }
    }
    return Status::Ok();
}

Result<std::unique_ptr<TableStore>> TableStore::Create(Pager &pager, std::vector<LogicalType> types,
                                                       Layout layout,
                                                       std::optional<RecordVersion> version)
{
    MAPSQL_RETURN_IF_ERROR(CheckLayoutFits(types, layout, pager.PageSize()));
    const RecordVersion chosen = version.value_or(RecordVersionFor(pager.PageSize()));
    std::unique_ptr<TableStore> store(
        new TableStore(pager, std::move(types), std::move(layout), chosen));
    MAPSQL_ASSIGN_OR_RETURN(WriteGuard root, pager.Allocate(PageType::kTableRoot));
    std::byte *data = root.Data().data();
    data[kRecordVersionOffset] = static_cast<std::byte>(chosen);
    StorePageId(data + kTablePageNextOffset, PageId::Invalid());
    StorePageId(data + kLastDirectoryOffset, root.Id());
    store->root_ = root.Id();
    store->last_directory_ = root.Id();
    return store;
}

Result<std::unique_ptr<TableStore>> TableStore::Open(Pager &pager, PageId root,
                                                     std::vector<LogicalType> types, Layout layout)
{
    RecordVersion version = RecordVersion::kWide;
    {
        MAPSQL_ASSIGN_OR_RETURN(const ReadGuard page, pager.Read(root, PageType::kTableRoot));
        const auto stored = std::to_integer<std::uint8_t>(page.Data()[kRecordVersionOffset]);
        if (stored > static_cast<std::uint8_t>(RecordVersion::kCompact))
        {
            return DamagedFile("a table's records have an unknown version " +
                               std::to_string(stored));
        }
        version = static_cast<RecordVersion>(stored);
    }
    std::unique_ptr<TableStore> store(
        new TableStore(pager, std::move(types), std::move(layout), version));
    store->root_ = root;
    MAPSQL_RETURN_IF_ERROR(store->ReadDirectory());
    return store;
}

Status TableStore::ReadDirectory()
{
    row_groups_.clear();
    last_rows_ = 0;
    std::uint32_t expected = 0;
    PageId last_directory;
    {
        MAPSQL_ASSIGN_OR_RETURN(const ReadGuard page, pager_.Read(root_, PageType::kTableRoot));
        expected = LoadLe<std::uint32_t>(page.Data().data() + kRowGroupCountOffset);
        last_directory = LoadPageId(page.Data().data() + kLastDirectoryOffset);
        live_rows_ = LoadLe<std::uint64_t>(page.Data().data() + kLiveRowsOffset);
    }
    PageId id = root_;
    for (std::uint32_t pages = 0; id.IsValid(); ++pages)
    {
        if (pages >= pager_.PageCount())
        {
            return DamagedFile("a table's row group directory loops");
        }
        const bool is_root = id == root_;
        MAPSQL_ASSIGN_OR_RETURN(
            const ReadGuard page,
            pager_.Read(id, is_root ? PageType::kTableRoot : PageType::kTableDirectory));
        const std::byte *data = page.Data().data();
        const std::uint32_t count = LoadLe<std::uint32_t>(data + kCountOffset);
        const std::size_t entries = is_root ? kRootEntries : kDirectoryEntries;
        if (entries + 4 * std::size_t{count} > pager_.PageSize())
        {
            return DamagedFile("a table directory page has too many entries");
        }
        for (std::uint32_t i = 0; i < count; ++i)
        {
            row_groups_.push_back(LoadPageId(data + entries + 4 * i));
        }
        last_directory_ = id;
        last_directory_count_ = count;
        id = LoadPageId(data + kTablePageNextOffset);
    }
    if (row_groups_.size() != expected || last_directory_ != last_directory)
    {
        return DamagedFile("a table's row group directory doesn't match its root");
    }
    if (!row_groups_.empty())
    {
        MAPSQL_ASSIGN_OR_RETURN(const RowGroupInfo info, ReadInfo(row_groups_.back()));
        last_rows_ = info.rows;
    }
    return Status::Ok();
}

Status TableStore::Refresh(bool root_changed)
{
    // An in-place change (Replace) keeps the row and deleted counts that validate totals, and
    // the tails are where this connection would append.
    totals_.clear();
    tails_.assign(layout_.groups.size(), std::nullopt);
    return root_changed ? ReadDirectory() : Status::Ok();
}

Result<TableStore::RowGroupInfo> TableStore::ReadInfo(PageId id)
{
    RowGroupInfo info;
    MAPSQL_RETURN_IF_ERROR(ReadInfoInto(id, info));
    return info;
}

Status TableStore::ReadInfoInto(PageId id, RowGroupInfo &info)
{
    MAPSQL_ASSIGN_OR_RETURN(const ReadGuard page, pager_.Read(id, PageType::kRowGroup));
    const std::byte *data = page.Data().data();
    info.first.clear();
    info.last.clear();
    info.rows = LoadLe<std::uint32_t>(data + kTablePageRowsOffset);
    info.deleted = LoadLe<std::uint32_t>(data + kDeletedOffset);
    info.bitmap = LoadPageId(data + kBitmapOffset);
    const std::uint32_t groups = LoadLe<std::uint32_t>(data + kGroupCountOffset);
    if (groups != layout_.groups.size())
    {
        return DamagedFile("a row group has " + std::to_string(groups) +
                           " column groups, but its table's layout has " +
                           std::to_string(layout_.groups.size()));
    }
    if (info.rows > layout_.row_group_size || info.deleted > info.rows ||
        info.bitmap.IsValid() != (info.deleted > 0))
    {
        return DamagedFile("a row group's counts are inconsistent");
    }
    for (std::uint32_t g = 0; g < groups; ++g)
    {
        info.first.push_back(LoadPageId(data + kBlocksOffset + 8 * g));
        info.last.push_back(LoadPageId(data + kBlocksOffset + 8 * g + 4));
    }
    return Status::Ok();
}

Status TableStore::WriteInfo(PageId id, const RowGroupInfo &info)
{
    MAPSQL_ASSIGN_OR_RETURN(WriteGuard page, pager_.Write(id, PageType::kRowGroup));
    std::byte *data = page.Data().data();
    StoreLe(data + kTablePageRowsOffset, info.rows);
    StoreLe(data + kDeletedOffset, info.deleted);
    StorePageId(data + kBitmapOffset, info.bitmap);
    StoreLe(data + kGroupCountOffset, static_cast<std::uint32_t>(info.first.size()));
    for (std::size_t g = 0; g < info.first.size(); ++g)
    {
        StorePageId(data + kBlocksOffset + 8 * g, info.first[g]);
        StorePageId(data + kBlocksOffset + 8 * g + 4, info.last[g]);
    }
    return Status::Ok();
}

Status TableStore::UpdateRoot(std::int64_t live_delta, bool count_row_group)
{
    MAPSQL_ASSIGN_OR_RETURN(WriteGuard page, pager_.Write(root_, PageType::kTableRoot));
    std::byte *data = page.Data().data();
    StoreLe(data + kLiveRowsOffset,
            LoadLe<std::uint64_t>(data + kLiveRowsOffset) + static_cast<std::uint64_t>(live_delta));
    if (count_row_group)
    {
        StoreLe(data + kRowGroupCountOffset,
                LoadLe<std::uint32_t>(data + kRowGroupCountOffset) + 1);
    }
    return Status::Ok();
}

Status TableStore::StartRowGroup()
{
    RowGroupInfo info;
    info.first.assign(layout_.groups.size(), PageId::Invalid());
    info.last = info.first;
    PageId id;
    {
        MAPSQL_ASSIGN_OR_RETURN(WriteGuard page, pager_.Allocate(PageType::kRowGroup));
        id = page.Id();
    }
    MAPSQL_RETURN_IF_ERROR(WriteInfo(id, info));

    const bool in_root = last_directory_ == root_;
    const std::size_t entries = in_root ? kRootEntries : kDirectoryEntries;
    if (last_directory_count_ == (pager_.PageSize() - entries) / 4)
    {
        PageId directory;
        {
            MAPSQL_ASSIGN_OR_RETURN(WriteGuard page, pager_.Allocate(PageType::kTableDirectory));
            StorePageId(page.Data().data() + kTablePageNextOffset, PageId::Invalid());
            directory = page.Id();
        }
        {
            MAPSQL_ASSIGN_OR_RETURN(WriteGuard previous,
                                    pager_.Write(last_directory_, in_root
                                                                      ? PageType::kTableRoot
                                                                      : PageType::kTableDirectory));
            StorePageId(previous.Data().data() + kTablePageNextOffset, directory);
        }
        {
            MAPSQL_ASSIGN_OR_RETURN(WriteGuard root, pager_.Write(root_, PageType::kTableRoot));
            StorePageId(root.Data().data() + kLastDirectoryOffset, directory);
        }
        last_directory_ = directory;
        last_directory_count_ = 0;
    }
    {
        const bool root = last_directory_ == root_;
        MAPSQL_ASSIGN_OR_RETURN(
            WriteGuard page,
            pager_.Write(last_directory_, root ? PageType::kTableRoot : PageType::kTableDirectory));
        std::byte *data = page.Data().data();
        StorePageId(data + (root ? kRootEntries : kDirectoryEntries) + 4 * last_directory_count_,
                    id);
        StoreLe(data + kCountOffset, last_directory_count_ + 1);
    }
    ++last_directory_count_;
    MAPSQL_RETURN_IF_ERROR(UpdateRoot(0, true));
    row_groups_.push_back(id);
    last_rows_ = 0;
    tails_.assign(layout_.groups.size(), std::nullopt);
    return Status::Ok();
}

Status TableStore::CheckUsable() const
{
    return broken_;
}

Status TableStore::StartChange()
{
    MAPSQL_RETURN_IF_ERROR(CheckUsable());
    if (catalog_)
    {
        pager_.NoteCatalogChange();
    }
    return Status::Ok();
}

std::size_t TableStore::MaxRecordSize(std::uint32_t group) const
{
    // A row may fill a page, as in SQLite: moving small values out would cost a page each.
    const std::size_t max_cell = SlottedPageView::MaxCellSize(pager_.PageSize());
    return std::max(max_cell, record_formats_[group].MinimumSize());
}

std::size_t TableStore::LargestInlineValue() const
{
    // A value over a quarter page moves to an overflow chain, so that a page still holds
    // several rows when one column is long (a body, a document).
    return SlottedPageView::MaxCellSize(pager_.PageSize()) / 4;
}

Result<RowId> TableStore::Append(std::span<const Value> row)
{
    MAPSQL_RETURN_IF_ERROR(StartChange());
    assert(row.size() == types_.size());
    for (std::size_t i = 0; i < row.size(); ++i)
    {
        assert(IsStorableAs(row[i], types_[i]));
    }
    Status status = Status::Ok();
    if (row_groups_.empty() || last_rows_ == layout_.row_group_size)
    {
        status = StartRowGroup();
    }
    if (status.IsOk())
    {
        status = AppendToGroups(row);
    }
    if (!status.IsOk())
    {
        broken_ = Status(status.Code(), "the table can't be changed until the database is "
                                        "reopened, because a change failed half-way: " +
                                            status.Message());
        return status;
    }
    return RowId(std::uint64_t{RowGroupCount() - 1} * layout_.row_group_size + last_rows_ - 1);
}

Status TableStore::AppendToGroups(std::span<const Value> row)
{
    const PageId page = row_groups_.back();
    // In members kept from row to row, for their memory.
    RowGroupInfo &info = append_info_;
    MAPSQL_RETURN_IF_ERROR(ReadInfoInto(page, info));
    std::vector<Value> &copied = append_copied_;
    for (std::uint32_t g = 0; g < layout_.groups.size(); ++g)
    {
        // A group of every column in order (the row layout's one group) takes the row as it is;
        // copying its values (texts included) was a good part of an insert.
        std::span<const Value> values = row;
        if (!whole_row_group_[g])
        {
            copied.clear();
            for (const std::uint32_t column : layout_.groups[g].columns)
            {
                copied.push_back(row[column]);
            }
            values = copied;
        }
        if (layout_.groups[g].format == GroupFormat::kRow)
        {
            MAPSQL_RETURN_IF_ERROR(AppendRecord(g, values, info.first[g], info.last[g]));
        }
        else
        {
            MAPSQL_RETURN_IF_ERROR(AppendColumnRow(g, values, info.first[g], info.last[g]));
        }
    }
    ++info.rows;
    MAPSQL_RETURN_IF_ERROR(WriteInfo(page, info));
    MAPSQL_RETURN_IF_ERROR(UpdateRoot(1, false));
    ++last_rows_;
    ++live_rows_;
    return Status::Ok();
}

Status TableStore::AppendRecord(std::uint32_t group, std::span<const Value> values, PageId &first,
                                PageId &last)
{
    std::vector<std::byte> &record = encoded_;
    MAPSQL_RETURN_IF_ERROR(record_formats_[group].EncodeInto(
        values, pager_, record, MaxRecordSize(group), LargestInlineValue()));
    if (last.IsValid())
    {
        MAPSQL_ASSIGN_OR_RETURN(WriteGuard page, pager_.Write(last, PageType::kRowBlock));
        if (SlottedPage(page.Data()).Insert(record))
        {
            return Status::Ok();
        }
    }
    MAPSQL_ASSIGN_OR_RETURN(WriteGuard fresh, pager_.Allocate(PageType::kRowBlock));
    SlottedPage slotted(fresh.Data());
    slotted.Init();
    [[maybe_unused]] const auto slot = slotted.Insert(record);
    assert(slot && "a record always fits in an empty page");
    if (last.IsValid())
    {
        MAPSQL_ASSIGN_OR_RETURN(WriteGuard previous, pager_.Write(last, PageType::kRowBlock));
        SlottedPage(previous.Data()).SetNextPage(fresh.Id());
    }
    else
    {
        first = fresh.Id();
    }
    last = fresh.Id();
    return Status::Ok();
}

Result<StoredValue> TableStore::Store(const Value &value, const LogicalType &type)
{
    StoredValue stored;
    MAPSQL_RETURN_IF_ERROR(StoreInto(value, type, stored));
    return stored;
}

Status TableStore::StoreInto(const Value &value, const LogicalType &type, StoredValue &stored)
{
    stored.null = value.IsNull();
    stored.overflow = false;
    stored.fixed = {};
    stored.bytes.clear(); // its memory stays for the next value
    if (stored.null)
    {
        return Status::Ok();
    }
    if (!type.IsVariableSize())
    {
        StoreFixedValue(value, stored.fixed.data());
        return Status::Ok();
    }
    const std::span<const std::byte> bytes = ValueBytes(value);
    if (bytes.size() > pager_.PageSize() / 8)
    {
        MAPSQL_ASSIGN_OR_RETURN(const PageId first, WriteOverflow(pager_, bytes));
        stored.overflow = true;
        stored.bytes.resize(kOverflowRefSize);
        StoreOverflowRef({first, bytes.size()}, reinterpret_cast<std::byte *>(stored.bytes.data()));
    }
    else
    {
        stored.bytes.assign(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    }
    return Status::Ok();
}

Status TableStore::AppendColumnRow(std::uint32_t group, std::span<const Value> values,
                                   PageId &first, PageId &last)
{
    const std::vector<LogicalType> &types = group_types_[group];
    std::vector<StoredValue> &stored = append_stored_; // kept from row to row
    stored.resize(values.size());
    for (std::size_t i = 0; i < values.size(); ++i)
    {
        MAPSQL_RETURN_IF_ERROR(StoreInto(values[i], types[i], stored[i]));
    }
    std::optional<ColumnPage> &tail = tails_[group];
    if (!tail && last.IsValid())
    {
        MAPSQL_ASSIGN_OR_RETURN(const ReadGuard page, pager_.Read(last, PageType::kColumnBlock));
        MAPSQL_ASSIGN_OR_RETURN(ColumnPage decoded, ColumnPage::Decode(page.Data(), types));
        tail = std::move(decoded);
    }
    const std::size_t capacity = pager_.PageSize();
    if (tail && tail->SizeWith(stored) <= capacity)
    {
        MAPSQL_ASSIGN_OR_RETURN(WriteGuard page, pager_.Write(last, PageType::kColumnBlock));
        if (!tail->AppendInPlace(page.Data(), stored))
        {
            tail->Add(stored);
            tail->Encode(page.Data());
        }
        return Status::Ok();
    }
    ColumnPage fresh(types, group_encodings_[group]);
    while (fresh.SizeWith(stored) > capacity)
    {
        // Even alone the row is too big: move its largest inline value to an overflow chain.
        std::size_t largest = stored.size();
        for (std::size_t i = 0; i < stored.size(); ++i)
        {
            if (types[i].IsVariableSize() && !stored[i].null && !stored[i].overflow &&
                stored[i].bytes.size() > kOverflowRefSize &&
                (largest == stored.size() || stored[i].bytes.size() > stored[largest].bytes.size()))
            {
                largest = i;
            }
        }
        if (largest == stored.size())
        {
            return Status(ErrorCode::kInternal, "a row doesn't fit in an empty column page");
        }
        const std::span<const std::byte> bytes = ValueBytes(values[largest]);
        MAPSQL_ASSIGN_OR_RETURN(const PageId chain, WriteOverflow(pager_, bytes));
        stored[largest].overflow = true;
        stored[largest].bytes.resize(kOverflowRefSize);
        StoreOverflowRef({chain, bytes.size()},
                         reinterpret_cast<std::byte *>(stored[largest].bytes.data()));
    }
    fresh.Add(stored);
    PageId id;
    {
        MAPSQL_ASSIGN_OR_RETURN(WriteGuard page, pager_.Allocate(PageType::kColumnBlock));
        fresh.Encode(page.Data());
        id = page.Id();
    }
    if (last.IsValid())
    {
        MAPSQL_ASSIGN_OR_RETURN(WriteGuard previous, pager_.Write(last, PageType::kColumnBlock));
        StorePageId(previous.Data().data() + kColumnNextOffset, id);
    }
    else
    {
        first = id;
    }
    last = id;
    tail = std::move(fresh);
    return Status::Ok();
}

Result<std::vector<bool>> TableStore::ReadDeleted(const RowGroupInfo &info)
{
    std::vector<bool> deleted(info.rows, false);
    if (info.deleted == 0)
    {
        return deleted;
    }
    MAPSQL_ASSIGN_OR_RETURN(const std::vector<std::byte> bits,
                            ReadOverflow(pager_, info.bitmap, BitmapBytes(layout_.row_group_size)));
    for (std::uint32_t row = 0; row < info.rows; ++row)
    {
        deleted[row] = BitAt(bits, row);
    }
    return deleted;
}

Status TableStore::DeleteMany(std::span<const RowId> ids)
{
    MAPSQL_RETURN_IF_ERROR(StartChange());
    std::int64_t deleted = 0;
    Status failed = Status::Ok();
    for (std::size_t i = 0; i < ids.size() && failed.IsOk();)
    {
        const std::uint64_t index = ids[i].Value() / layout_.row_group_size;
        if (!ids[i].IsValid() || index >= row_groups_.size())
        {
            failed = NoSuchRow(ids[i]);
            break;
        }
        const PageId page = row_groups_[index];
        MAPSQL_ASSIGN_OR_RETURN(RowGroupInfo info, ReadInfo(page));
        std::vector<std::byte> bits(BitmapBytes(layout_.row_group_size));
        if (info.bitmap.IsValid())
        {
            MAPSQL_ASSIGN_OR_RETURN(bits, ReadOverflow(pager_, info.bitmap, bits.size()));
        }
        std::uint32_t marked = 0;
        for (; i < ids.size() && ids[i].Value() / layout_.row_group_size == index; ++i)
        {
            const std::uint64_t offset = ids[i].Value() % layout_.row_group_size;
            if (offset >= info.rows || BitAt(bits, offset))
            {
                failed = NoSuchRow(ids[i]);
                break;
            }
            bits[offset / 8] |= static_cast<std::byte>(1u << (offset % 8));
            ++marked;
        }
        if (marked > 0)
        {
            if (info.bitmap.IsValid())
            {
                MAPSQL_RETURN_IF_ERROR(RewriteOverflow(pager_, info.bitmap, bits));
            }
            else
            {
                MAPSQL_ASSIGN_OR_RETURN(info.bitmap, WriteOverflow(pager_, bits));
            }
            info.deleted += marked;
            MAPSQL_RETURN_IF_ERROR(WriteInfo(page, info));
            deleted += marked;
            live_rows_ -= marked;
        }
    }
    // The rows deleted before a failure stay deleted, as one by one; the root counts them too.
    if (deleted > 0)
    {
        MAPSQL_RETURN_IF_ERROR(UpdateRoot(-deleted, false));
    }
    return failed;
}

Result<bool> TableStore::IsLive(RowId id)
{
    const std::uint64_t index = id.Value() / layout_.row_group_size;
    if (!id.IsValid() || index >= row_groups_.size())
    {
        return false;
    }
    RowGroupInfo &info = live_info_;
    MAPSQL_RETURN_IF_ERROR(ReadInfoInto(row_groups_[index], info));
    const std::uint64_t offset = id.Value() % layout_.row_group_size;
    if (offset >= info.rows)
    {
        return false;
    }
    if (info.deleted == 0)
    {
        return true; // no bitmap to read
    }
    MAPSQL_ASSIGN_OR_RETURN(const std::vector<std::byte> bits,
                            ReadOverflow(pager_, info.bitmap, BitmapBytes(layout_.row_group_size)));
    return !BitAt(bits, offset);
}

Status TableStore::Delete(RowId id)
{
    MAPSQL_RETURN_IF_ERROR(StartChange());
    MAPSQL_ASSIGN_OR_RETURN(const bool live, IsLive(id));
    if (!live)
    {
        return NoSuchRow(id);
    }
    const PageId page = row_groups_[id.Value() / layout_.row_group_size];
    const std::size_t offset = id.Value() % layout_.row_group_size;
    MAPSQL_ASSIGN_OR_RETURN(RowGroupInfo info, ReadInfo(page));
    std::vector<std::byte> bits(BitmapBytes(layout_.row_group_size));
    if (info.bitmap.IsValid())
    {
        MAPSQL_ASSIGN_OR_RETURN(bits, ReadOverflow(pager_, info.bitmap, bits.size()));
    }
    bits[offset / 8] |= static_cast<std::byte>(1u << (offset % 8));
    if (info.bitmap.IsValid())
    {
        MAPSQL_RETURN_IF_ERROR(RewriteOverflow(pager_, info.bitmap, bits));
    }
    else
    {
        MAPSQL_ASSIGN_OR_RETURN(info.bitmap, WriteOverflow(pager_, bits));
    }
    ++info.deleted;
    MAPSQL_RETURN_IF_ERROR(WriteInfo(page, info));
    MAPSQL_RETURN_IF_ERROR(UpdateRoot(-1, false));
    --live_rows_;
    return Status::Ok();
}

Status TableStore::ReadBlock(const RowGroupInfo &info, std::uint32_t group,
                             std::span<const std::uint32_t> indexes,
                             const std::function<void(std::uint32_t, std::vector<Value> &)> &visit)
{
    std::uint32_t row = 0;
    std::vector<Value> values;
    PageId id = info.first[group];
    for (std::uint32_t pages = 0; id.IsValid(); ++pages)
    {
        if (pages >= pager_.PageCount())
        {
            return DamagedFile("a block's page chain loops");
        }
        if (layout_.groups[group].format == GroupFormat::kRow)
        {
            MAPSQL_ASSIGN_OR_RETURN(const ReadGuard page, pager_.Read(id, PageType::kRowBlock));
            const SlottedPageView view(page.Data());
            for (std::uint16_t slot = 0; slot < view.SlotCount(); ++slot)
            {
                MAPSQL_ASSIGN_OR_RETURN(const std::span<const std::byte> record, view.Get(slot));
                MAPSQL_RETURN_IF_ERROR(
                    record_formats_[group].Decode(record, pager_, indexes, values));
                if (row >= info.rows)
                {
                    return DamagedFile("a block holds more rows than its row group");
                }
                visit(row++, values);
            }
            id = view.NextPage();
            continue;
        }
        // Only the columns asked for, read straight from the page.
        std::vector<std::vector<Value>> columns(indexes.size());
        std::uint32_t page_rows = 0;
        PageId next;
        {
            MAPSQL_ASSIGN_OR_RETURN(const ReadGuard page, pager_.Read(id, PageType::kColumnBlock));
            page_rows = LoadLe<std::uint32_t>(page.Data().data() + kColumnRowsOffset);
            next = LoadPageId(page.Data().data() + kColumnNextOffset);
            for (std::size_t k = 0; k < indexes.size(); ++k)
            {
                MAPSQL_RETURN_IF_ERROR(ColumnPage::ReadColumn(page.Data(), group_types_[group],
                                                              indexes[k], pager_, columns[k]));
            }
        }
        if (page_rows == 0)
        {
            return DamagedFile("a column page has no rows");
        }
        for (std::uint32_t r = 0; r < page_rows; ++r)
        {
            if (row >= info.rows)
            {
                return DamagedFile("a block holds more rows than its row group");
            }
            values.clear();
            for (std::vector<Value> &column : columns)
            {
                values.push_back(std::move(column[r]));
            }
            visit(row++, values);
        }
        id = next;
    }
    if (row != info.rows)
    {
        return DamagedFile("a block holds fewer rows than its row group");
    }
    return Status::Ok();
}

Status TableStore::ReadRowGroup(std::uint32_t index, std::span<const std::uint32_t> columns,
                                RowBatch &out)
{
    assert(index < row_groups_.size());
    MAPSQL_ASSIGN_OR_RETURN(const RowGroupInfo info, ReadInfo(row_groups_[index]));
    MAPSQL_ASSIGN_OR_RETURN(const std::vector<bool> deleted, ReadDeleted(info));
    out.row_ids.clear();
    out.columns.assign(columns.size(), {});
    const std::uint64_t base = std::uint64_t{index} * layout_.row_group_size;
    for (std::uint32_t row = 0; row < info.rows; ++row)
    {
        if (!deleted[row])
        {
            out.row_ids.emplace_back(base + row);
        }
    }
    for (std::uint32_t g = 0; g < layout_.groups.size(); ++g)
    {
        std::vector<std::size_t> targets; // positions in `columns`
        std::vector<std::uint32_t> indexes;
        for (std::size_t k = 0; k < columns.size(); ++k)
        {
            assert(columns[k] < types_.size());
            if (places_[columns[k]].group == g)
            {
                targets.push_back(k);
                indexes.push_back(places_[columns[k]].index);
            }
        }
        if (targets.empty())
        {
            continue;
        }
        if (layout_.groups[g].format == GroupFormat::kColumn)
        {
            // Column by column, page by page, straight into the batch: no row-by-row visit.
            std::uint32_t row = 0;
            std::vector<Value> values;
            PageId id = info.first[g];
            for (std::uint32_t pages = 0; id.IsValid(); ++pages)
            {
                if (pages >= pager_.PageCount())
                {
                    return DamagedFile("a block's page chain loops");
                }
                MAPSQL_ASSIGN_OR_RETURN(const ReadGuard page,
                                        pager_.Read(id, PageType::kColumnBlock));
                const std::uint32_t page_rows =
                    LoadLe<std::uint32_t>(page.Data().data() + kColumnRowsOffset);
                if (page_rows == 0 || row + std::uint64_t{page_rows} > info.rows)
                {
                    return DamagedFile(page_rows == 0
                                           ? "a column page has no rows"
                                           : "a block holds more rows than its row group");
                }
                for (std::size_t j = 0; j < targets.size(); ++j)
                {
                    values.clear();
                    MAPSQL_RETURN_IF_ERROR(ColumnPage::ReadColumn(page.Data(), group_types_[g],
                                                                  indexes[j], pager_, values));
                    std::vector<Value> &column = out.columns[targets[j]];
                    for (std::uint32_t r = 0; r < page_rows; ++r)
                    {
                        if (!deleted[row + r])
                        {
                            column.push_back(std::move(values[r]));
                        }
                    }
                }
                row += page_rows;
                id = LoadPageId(page.Data().data() + kColumnNextOffset);
            }
            if (row != info.rows)
            {
                return DamagedFile("a block holds fewer rows than its row group");
            }
            continue;
        }
        MAPSQL_RETURN_IF_ERROR(ReadBlock(info, g, indexes,
                                         [&](std::uint32_t row, std::vector<Value> &values)
                                         {
                                             if (deleted[row])
                                             {
                                                 return;
                                             }
                                             for (std::size_t j = 0; j < targets.size(); ++j)
                                             {
                                                 out.columns[targets[j]].push_back(
                                                     std::move(values[j]));
                                             }
                                         }));
    }
    return Status::Ok();
}

Status TableStore::ReadRowGroupInto(std::uint32_t index, std::span<const std::uint32_t> columns,
                                    std::span<Vector *const> out, std::vector<RowId> &row_ids)
{
    assert(index < row_groups_.size() && out.size() == columns.size());
    MAPSQL_ASSIGN_OR_RETURN(const RowGroupInfo info, ReadInfo(row_groups_[index]));
    MAPSQL_ASSIGN_OR_RETURN(const std::vector<bool> deleted, ReadDeleted(info));
    row_ids.clear();
    const std::uint64_t base = std::uint64_t{index} * layout_.row_group_size;
    for (std::uint32_t row = 0; row < info.rows; ++row)
    {
        if (!deleted[row])
        {
            row_ids.emplace_back(base + row);
        }
    }
    for (Vector *vector : out)
    {
        vector->Reset(row_ids.size());
    }
    std::vector<std::size_t> targets; // positions in `columns`
    std::vector<StoredKind> kinds;    // of each target's column
    for (std::uint32_t g = 0; g < layout_.groups.size(); ++g)
    {
        targets.clear();
        for (std::size_t k = 0; k < columns.size(); ++k)
        {
            assert(columns[k] < types_.size());
            if (places_[columns[k]].group == g)
            {
                targets.push_back(k);
            }
        }
        if (targets.empty())
        {
            continue;
        }
        const bool row_format = layout_.groups[g].format == GroupFormat::kRow;
        kinds.clear();
        for (const std::size_t k : targets)
        {
            kinds.push_back(StoredKindOf(types_[columns[k]]));
        }
        std::uint32_t row = 0;   // the row group's row the next page starts at
        std::size_t written = 0; // the live rows written so far
        PageId id = info.first[g];
        for (std::uint32_t pages = 0; id.IsValid(); ++pages)
        {
            if (pages >= pager_.PageCount())
            {
                return DamagedFile("a block's page chain loops");
            }
            MAPSQL_ASSIGN_OR_RETURN(
                const ReadGuard page,
                pager_.Read(id, row_format ? PageType::kRowBlock : PageType::kColumnBlock));
            if (row_format)
            {
                const SlottedPageView view(page.Data());
                for (std::uint16_t slot = 0; slot < view.SlotCount(); ++slot, ++row)
                {
                    if (row >= info.rows)
                    {
                        return DamagedFile("a block holds more rows than its row group");
                    }
                    if (deleted[row])
                    {
                        continue;
                    }
                    MAPSQL_ASSIGN_OR_RETURN(const std::span<const std::byte> record,
                                            view.Get(slot));
                    for (std::size_t t = 0; t < targets.size(); ++t)
                    {
                        const std::size_t k = targets[t];
                        MAPSQL_ASSIGN_OR_RETURN(
                            const StoredField field,
                            record_formats_[g].FieldAt(record, places_[columns[k]].index));
                        Vector &vector = *out[k];
                        if (field.null)
                        {
                            vector.SetNull(written);
                        }
                        else if (kinds[t] != StoredKind::kBytes)
                        {
                            MAPSQL_RETURN_IF_ERROR(
                                PutFixed(vector, written, kinds[t], field.bytes.data()));
                        }
                        else if (!field.overflow)
                        {
                            vector.AssignString(
                                written,
                                std::string_view(reinterpret_cast<const char *>(field.bytes.data()),
                                                 field.bytes.size()));
                        }
                        else
                        {
                            MAPSQL_RETURN_IF_ERROR(
                                PutStored(vector, written, types_[columns[k]], field, pager_));
                        }
                    }
                    ++written;
                }
                id = view.NextPage();
                continue;
            }
            const std::uint32_t page_rows =
                LoadLe<std::uint32_t>(page.Data().data() + kColumnRowsOffset);
            if (page_rows == 0 || row + std::uint64_t{page_rows} > info.rows)
            {
                return DamagedFile(page_rows == 0 ? "a column page has no rows"
                                                  : "a block holds more rows than its row group");
            }
            std::size_t next = written;
            for (const std::size_t k : targets)
            {
                next = written;
                MAPSQL_RETURN_IF_ERROR(ColumnPage::ReadColumnInto(page.Data(), group_types_[g],
                                                                  places_[columns[k]].index, pager_,
                                                                  deleted, row, *out[k], next));
            }
            written = next;
            row += page_rows;
            id = LoadPageId(page.Data().data() + kColumnNextOffset);
        }
        if (row != info.rows)
        {
            return DamagedFile("a block holds fewer rows than its row group");
        }
    }
    return Status::Ok();
}

Result<ColumnTotals> TableStore::Totals(std::uint32_t index, std::uint32_t column)
{
    assert(index < row_groups_.size() && column < types_.size());
    MAPSQL_ASSIGN_OR_RETURN(const RowGroupInfo info, ReadInfo(row_groups_[index]));
    const std::uint64_t key = std::uint64_t{index} * types_.size() + column;
    if (const auto found = totals_.find(key); found != totals_.end() &&
                                              found->second.rows == info.rows &&
                                              found->second.deleted == info.deleted)
    {
        return found->second.totals;
    }
    Vector values(types_[column]);
    Vector *out[] = {&values};
    const std::uint32_t columns[] = {column};
    std::vector<RowId> ids;
    MAPSQL_RETURN_IF_ERROR(ReadRowGroupInto(index, columns, out, ids));
    ColumnTotals totals;
    totals.rows = ids.size();
    totals.min = Value::Null(types_[column]);
    totals.max = Value::Null(types_[column]);
    totals.summed = values.Physical() == PhysicalType::kInteger;
    std::size_t min_row = 0;
    std::size_t max_row = 0;
    for (std::size_t row = 0; row < ids.size(); ++row)
    {
        if (values.IsNull(row))
        {
            continue;
        }
        if (values.Physical() == PhysicalType::kFloat && std::isnan(values.GetFloat(row)))
        {
            totals.nan = true;
        }
        if (totals.values == 0)
        {
            min_row = max_row = row;
        }
        else
        {
            min_row = CompareRows(values, row, values, min_row) < 0 ? row : min_row;
            max_row = CompareRows(values, row, values, max_row) > 0 ? row : max_row;
        }
        if (totals.summed)
        {
            totals.summed = CheckedAdd(totals.sum, values.GetInteger(row), totals.sum);
            totals.low = totals.values == 0 ? totals.sum : std::min(totals.low, totals.sum);
            totals.high = totals.values == 0 ? totals.sum : std::max(totals.high, totals.sum);
        }
        ++totals.values;
    }
    if (totals.values > 0)
    {
        totals.min = values.GetValue(min_row);
        totals.max = values.GetValue(max_row);
    }
    totals_[key] = KeptTotals{info.rows, info.deleted, totals};
    return totals;
}

Status TableStore::Scan(std::span<const std::uint32_t> columns,
                        const std::function<Status(RowId, std::span<const Value>)> &visit)
{
    RowBatch batch;
    std::vector<Value> row(columns.size());
    for (std::uint32_t index = 0; index < row_groups_.size(); ++index)
    {
        MAPSQL_RETURN_IF_ERROR(ReadRowGroup(index, columns, batch));
        for (std::size_t r = 0; r < batch.row_ids.size(); ++r)
        {
            for (std::size_t k = 0; k < columns.size(); ++k)
            {
                row[k] = std::move(batch.columns[k][r]);
            }
            MAPSQL_RETURN_IF_ERROR(visit(batch.row_ids[r], row));
        }
    }
    return Status::Ok();
}

Status TableStore::Get(RowId id, std::span<const std::uint32_t> columns, std::vector<Value> &out)
{
    MAPSQL_ASSIGN_OR_RETURN(const bool live, IsLive(id));
    if (!live)
    {
        return NoSuchRow(id);
    }
    MAPSQL_ASSIGN_OR_RETURN(const RowGroupInfo info,
                            ReadInfo(row_groups_[id.Value() / layout_.row_group_size]));
    const auto target = static_cast<std::uint32_t>(id.Value() % layout_.row_group_size);
    out.assign(columns.size(), Value());
    for (std::uint32_t g = 0; g < layout_.groups.size(); ++g)
    {
        std::vector<std::size_t> targets;
        for (std::size_t k = 0; k < columns.size(); ++k)
        {
            if (places_[columns[k]].group == g)
            {
                targets.push_back(k);
            }
        }
        if (targets.empty())
        {
            continue;
        }
        // Find the page holding the row: from the block's directory when the row group is done,
        // otherwise by counting rows page by page.
        std::uint32_t offset = target;
        PageId page_id = info.first[g];
        MAPSQL_ASSIGN_OR_RETURN(
            const BlockDirectory *directory,
            DirectoryFor(static_cast<std::uint32_t>(id.Value() / layout_.row_group_size), info, g));
        if (directory != nullptr)
        {
            const auto after = std::upper_bound(directory->first_rows.begin(),
                                                directory->first_rows.end(), target);
            if (after == directory->first_rows.begin())
            {
                return DamagedFile("a block holds fewer rows than its row group");
            }
            const auto page = static_cast<std::size_t>(after - directory->first_rows.begin()) - 1;
            page_id = directory->pages[page];
            offset = target - directory->first_rows[page];
        }
        for (std::uint32_t pages = 0;; ++pages)
        {
            if (!page_id.IsValid() || pages >= pager_.PageCount())
            {
                return DamagedFile("a block holds fewer rows than its row group");
            }
            if (layout_.groups[g].format == GroupFormat::kRow)
            {
                MAPSQL_ASSIGN_OR_RETURN(const ReadGuard page,
                                        pager_.Read(page_id, PageType::kRowBlock));
                const SlottedPageView view(page.Data());
                if (offset < view.SlotCount())
                {
                    MAPSQL_ASSIGN_OR_RETURN(const std::span<const std::byte> record,
                                            view.Get(static_cast<std::uint16_t>(offset)));
                    for (const std::size_t k : targets)
                    {
                        MAPSQL_ASSIGN_OR_RETURN(
                            out[k], record_formats_[g].DecodeColumn(record, pager_,
                                                                    places_[columns[k]].index));
                    }
                    break;
                }
                offset -= view.SlotCount();
                page_id = view.NextPage();
                continue;
            }
            std::uint32_t rows = 0;
            PageId next;
            bool found = false;
            {
                MAPSQL_ASSIGN_OR_RETURN(const ReadGuard page,
                                        pager_.Read(page_id, PageType::kColumnBlock));
                rows = LoadLe<std::uint32_t>(page.Data().data() + kColumnRowsOffset);
                next = LoadPageId(page.Data().data() + kColumnNextOffset);
                if (offset < rows)
                {
                    for (const std::size_t k : targets)
                    {
                        MAPSQL_ASSIGN_OR_RETURN(out[k],
                                                ColumnPage::ReadValue(page.Data(), group_types_[g],
                                                                      places_[columns[k]].index,
                                                                      offset, pager_));
                    }
                    found = true;
                }
            }
            if (found)
            {
                break;
            }
            if (rows == 0)
            {
                return DamagedFile("a column page has no rows");
            }
            offset -= rows;
            page_id = next;
        }
    }
    return Status::Ok();
}

Status TableStore::GetInto(std::span<const RowId> ids, std::span<const std::uint32_t> columns,
                           std::span<Vector *const> out)
{
    assert(out.size() == columns.size());
    for (Vector *vector : out)
    {
        vector->Reset(ids.size());
    }
    // Per column group, the requested columns it holds and the page the last row was on: made
    // again only for other columns than last time.
    std::vector<FetchGroup> &groups = fetch_groups_;
    if (groups.size() != layout_.groups.size() ||
        !std::equal(columns.begin(), columns.end(), fetch_columns_.begin(), fetch_columns_.end()))
    {
        fetch_columns_.assign(columns.begin(), columns.end());
        groups.clear();
        groups.resize(layout_.groups.size());
        for (std::size_t k = 0; k < columns.size(); ++k)
        {
            assert(columns[k] < types_.size());
            FetchGroup &group = groups[places_[columns[k]].group];
            group.targets.push_back(k);
            group.kinds.push_back(StoredKindOf(types_[columns[k]]));
        }
        for (std::uint32_t g = 0; g < groups.size(); ++g)
        {
            groups[g].row_format = layout_.groups[g].format == GroupFormat::kRow;
        }
    }
    // The pages are let go however this returns.
    struct Release
    {
        std::vector<FetchGroup> &groups;
        ~Release()
        {
            for (FetchGroup &group : groups)
            {
                group.page.reset();
            }
        }
    } release{groups};
    std::uint64_t current = std::numeric_limits<std::uint64_t>::max(); // the row group read
    RowGroupInfo &info = fetch_info_;
    std::vector<std::byte> deleted; // the row group's bitmap, if it has deleted rows
    for (std::size_t i = 0; i < ids.size(); ++i)
    {
        const std::uint64_t row_group = ids[i].Value() / layout_.row_group_size;
        const auto target = static_cast<std::uint32_t>(ids[i].Value() % layout_.row_group_size);
        if (!ids[i].IsValid() || row_group >= row_groups_.size())
        {
            return NoSuchRow(ids[i]);
        }
        if (row_group != current)
        {
            for (FetchGroup &group : groups)
            {
                group.page.reset();
            }
            MAPSQL_RETURN_IF_ERROR(ReadInfoInto(row_groups_[row_group], info));
            deleted.clear(); // a row group with no deletes has no bitmap to read
            if (info.deleted > 0)
            {
                MAPSQL_ASSIGN_OR_RETURN(deleted, ReadOverflow(pager_, info.bitmap,
                                                              BitmapBytes(layout_.row_group_size)));
            }
            current = row_group;
        }
        if (target >= info.rows || (!deleted.empty() && BitAt(deleted, target)))
        {
            return NoSuchRow(ids[i]);
        }
        for (std::uint32_t g = 0; g < groups.size(); ++g)
        {
            FetchGroup &group = groups[g];
            if (group.targets.empty())
            {
                continue;
            }
            if (!group.page || target < group.first || target >= group.first + group.rows)
            {
                group.page.reset();
                MAPSQL_ASSIGN_OR_RETURN(
                    const Located at,
                    Locate(static_cast<std::uint32_t>(row_group), info, g, target));
                MAPSQL_ASSIGN_OR_RETURN(ReadGuard page,
                                        pager_.Read(at.page, group.row_format
                                                                 ? PageType::kRowBlock
                                                                 : PageType::kColumnBlock));
                group.rows = group.row_format
                                 ? SlottedPageView(page.Data()).SlotCount()
                                 : LoadLe<std::uint32_t>(page.Data().data() + kColumnRowsOffset);
                group.first = target - at.offset;
                group.page.emplace(std::move(page));
            }
            const std::uint32_t offset = target - group.first;
            const std::span<const std::byte> data = group.page->Data();
            if (!group.row_format)
            {
                for (const std::size_t k : group.targets)
                {
                    MAPSQL_RETURN_IF_ERROR(ColumnPage::ReadValueInto(data, group_types_[g],
                                                                     places_[columns[k]].index,
                                                                     offset, pager_, *out[k], i));
                }
                continue;
            }
            MAPSQL_ASSIGN_OR_RETURN(const std::span<const std::byte> record,
                                    SlottedPageView(data).Get(static_cast<std::uint16_t>(offset)));
            for (std::size_t t = 0; t < group.targets.size(); ++t)
            {
                const std::size_t k = group.targets[t];
                MAPSQL_ASSIGN_OR_RETURN(
                    const StoredField field,
                    record_formats_[g].FieldAt(record, places_[columns[k]].index));
                Vector &vector = *out[k];
                if (field.null)
                {
                    vector.SetNull(i);
                }
                else if (group.kinds[t] != StoredKind::kBytes)
                {
                    MAPSQL_RETURN_IF_ERROR(PutFixed(vector, i, group.kinds[t], field.bytes.data()));
                }
                else if (!field.overflow)
                {
                    vector.AssignString(
                        i, std::string_view(reinterpret_cast<const char *>(field.bytes.data()),
                                            field.bytes.size()));
                }
                else
                {
                    MAPSQL_RETURN_IF_ERROR(PutStored(vector, i, types_[columns[k]], field, pager_));
                }
            }
        }
    }
    return Status::Ok();
}

Result<TableStore::Located> TableStore::Locate(std::uint32_t row_group, const RowGroupInfo &info,
                                               std::uint32_t group, std::uint32_t target)
{
    Located at{info.first[group], target};
    MAPSQL_ASSIGN_OR_RETURN(const BlockDirectory *directory, DirectoryFor(row_group, info, group));
    if (directory != nullptr)
    {
        const auto after =
            std::upper_bound(directory->first_rows.begin(), directory->first_rows.end(), target);
        if (after == directory->first_rows.begin())
        {
            return DamagedFile("a block holds fewer rows than its row group");
        }
        const auto page = static_cast<std::size_t>(after - directory->first_rows.begin()) - 1;
        return Located{directory->pages[page], target - directory->first_rows[page]};
    }
    for (std::uint32_t pages = 0;; ++pages)
    {
        if (!at.page.IsValid() || pages >= pager_.PageCount())
        {
            return DamagedFile("a block holds fewer rows than its row group");
        }
        std::uint32_t rows = 0;
        PageId next;
        if (layout_.groups[group].format == GroupFormat::kRow)
        {
            MAPSQL_ASSIGN_OR_RETURN(const ReadGuard page,
                                    pager_.Read(at.page, PageType::kRowBlock));
            const SlottedPageView view(page.Data());
            rows = view.SlotCount();
            next = view.NextPage();
        }
        else
        {
            MAPSQL_ASSIGN_OR_RETURN(const ReadGuard page,
                                    pager_.Read(at.page, PageType::kColumnBlock));
            rows = LoadLe<std::uint32_t>(page.Data().data() + kColumnRowsOffset);
            next = LoadPageId(page.Data().data() + kColumnNextOffset);
        }
        if (at.offset < rows)
        {
            return at;
        }
        if (rows == 0)
        {
            return DamagedFile("a block's page holds no rows");
        }
        at.offset -= rows;
        at.page = next;
    }
}

Result<bool> TableStore::Replace(RowId id, std::span<const Value> row,
                                 std::span<const std::uint32_t> changed)
{
    MAPSQL_RETURN_IF_ERROR(StartChange());
    assert(row.size() == types_.size());
    MAPSQL_ASSIGN_OR_RETURN(const bool live, IsLive(id));
    if (!live)
    {
        return NoSuchRow(id);
    }
    const auto row_group = static_cast<std::uint32_t>(id.Value() / layout_.row_group_size);
    const auto target = static_cast<std::uint32_t>(id.Value() % layout_.row_group_size);
    // Its work goes in members kept from one replace to the next, for their memory.
    RowGroupInfo &info = replace_info_;
    MAPSQL_RETURN_IF_ERROR(ReadInfoInto(row_groups_[row_group], info));
    std::vector<bool> &touched = replace_touched_;
    touched.assign(layout_.groups.size(), false);
    for (const std::uint32_t column : changed)
    {
        touched[places_[column].group] = true;
    }

    // First, with nothing changed yet, whether every group can take its new values. A row-format
    // group's new record is made now (which may write overflow chains, freed again if anything
    // can't be done in place).
    std::vector<NewRecord> &kept_records = replace_records_;
    std::size_t made_count = 0;
    const auto records = [&]
    { return std::span<const NewRecord>(kept_records.data(), made_count); };
    const auto undo = [&]() -> Status
    {
        for (const NewRecord &made : records())
        {
            MAPSQL_RETURN_IF_ERROR(record_formats_[made.group].FreeOverflow(made.record, pager_));
        }
        return Status::Ok();
    };
    std::vector<Value> &copied = replace_values_;
    for (std::uint32_t g = 0; g < layout_.groups.size(); ++g)
    {
        if (!touched[g])
        {
            continue;
        }
        MAPSQL_ASSIGN_OR_RETURN(const Located at, Locate(row_group, info, g, target));
        if (layout_.groups[g].format == GroupFormat::kColumn)
        {
            MAPSQL_ASSIGN_OR_RETURN(const ReadGuard page,
                                    pager_.Read(at.page, PageType::kColumnBlock));
            for (const std::uint32_t column : changed)
            {
                if (places_[column].group != g)
                {
                    continue;
                }
                MAPSQL_ASSIGN_OR_RETURN(
                    const bool can,
                    ColumnPage::CanOverwrite(page.Data(), group_types_[g], places_[column].index));
                if (!can)
                {
                    MAPSQL_RETURN_IF_ERROR(undo());
                    return false;
                }
            }
            continue;
        }
        // A group of every column in order takes the row as it is, as appends do.
        std::span<const Value> values = row;
        if (!whole_row_group_[g])
        {
            copied.clear();
            for (const std::uint32_t column : layout_.groups[g].columns)
            {
                copied.push_back(row[column]);
            }
            values = copied;
        }
        // Whether it fits is known from its size, before anything (an overflow chain) is written:
        // a grown record in a full page, as appends leave pages, costs no encoding.
        {
            MAPSQL_ASSIGN_OR_RETURN(const ReadGuard page,
                                    pager_.Read(at.page, PageType::kRowBlock));
            const SlottedPageView view(page.Data());
            if (at.offset >= view.SlotCount() ||
                !view.IsLive(static_cast<std::uint16_t>(at.offset)))
            {
                return DamagedFile("a row's record is missing from its page");
            }
            const std::size_t size =
                record_formats_[g].EncodedSize(values, MaxRecordSize(g), LargestInlineValue());
            if (!view.CanUpdate(static_cast<std::uint16_t>(at.offset), size))
            {
                MAPSQL_RETURN_IF_ERROR(undo());
                return false;
            }
        }
        if (made_count == kept_records.size())
        {
            kept_records.emplace_back();
        }
        NewRecord &record = kept_records[made_count];
        record.group = g;
        record.at = at;
        MAPSQL_RETURN_IF_ERROR(record_formats_[g].EncodeInto(
            values, pager_, record.record, MaxRecordSize(g), LargestInlineValue()));
        ++made_count;
    }

    // Then the changes, which can't fail but for I/O; one that does leaves the table half-changed
    // until the transaction rolls back, as a failed Append does.
    Status status = Status::Ok();
    const auto apply = [&]() -> Status
    {
        for (const NewRecord &made : records())
        {
            MAPSQL_ASSIGN_OR_RETURN(WriteGuard page,
                                    pager_.Write(made.at.page, PageType::kRowBlock));
            SlottedPage slotted(page.Data());
            const auto slot = static_cast<std::uint16_t>(made.at.offset);
            MAPSQL_ASSIGN_OR_RETURN(const std::span<const std::byte> cell, slotted.Get(slot));
            std::vector<std::byte> &old = replace_old_; // for its overflow chains, freed after
            old.assign(cell.begin(), cell.end());
            MAPSQL_ASSIGN_OR_RETURN(const bool updated, slotted.Update(slot, made.record));
            if (!updated)
            {
                return Status(ErrorCode::kInternal, "a record that fitted its page didn't");
            }
            page.Release();
            MAPSQL_RETURN_IF_ERROR(record_formats_[made.group].FreeOverflow(old, pager_));
        }
        for (std::uint32_t g = 0; g < layout_.groups.size(); ++g)
        {
            if (!touched[g] || layout_.groups[g].format != GroupFormat::kColumn)
            {
                continue;
            }
            MAPSQL_ASSIGN_OR_RETURN(const Located at, Locate(row_group, info, g, target));
            MAPSQL_ASSIGN_OR_RETURN(WriteGuard page, pager_.Write(at.page, PageType::kColumnBlock));
            for (const std::uint32_t column : changed)
            {
                if (places_[column].group != g)
                {
                    continue;
                }
                MAPSQL_ASSIGN_OR_RETURN(const StoredValue stored,
                                        Store(row[column], group_types_[g][places_[column].index]));
                MAPSQL_RETURN_IF_ERROR(ColumnPage::Overwrite(
                    page.Data(), group_types_[g], places_[column].index, at.offset, stored));
            }
            // The last page's decoded copy, which appends extend, would bring the old value back.
            tails_[g].reset();
        }
        return Status::Ok();
    };
    status = apply();
    if (!status.IsOk())
    {
        broken_ = Status(status.Code(), "the table can't be changed until the database is "
                                        "reopened, because a change failed half-way: " +
                                            status.Message());
        return status;
    }
    for (const std::uint32_t column : changed)
    {
        totals_.erase(std::uint64_t{row_group} * types_.size() + column);
    }
    return true;
}

Result<const TableStore::BlockDirectory *>
TableStore::DirectoryFor(std::uint32_t row_group, const RowGroupInfo &info, std::uint32_t group)
{
    const bool done = row_group + 1 < row_groups_.size() || info.rows == layout_.row_group_size;
    if (!done)
    {
        return static_cast<const BlockDirectory *>(nullptr);
    }
    const std::uint64_t key = std::uint64_t{row_group} * layout_.groups.size() + group;
    if (const auto found = directories_.find(key); found != directories_.end())
    {
        return &found->second;
    }
    BlockDirectory directory;
    std::uint32_t rows = 0;
    PageId id = info.first[group];
    for (std::uint32_t pages = 0; id.IsValid(); ++pages)
    {
        if (pages >= pager_.PageCount())
        {
            return DamagedFile("a block's page chain loops");
        }
        std::uint32_t page_rows = 0;
        PageId next;
        if (layout_.groups[group].format == GroupFormat::kRow)
        {
            MAPSQL_ASSIGN_OR_RETURN(const ReadGuard page, pager_.Read(id, PageType::kRowBlock));
            const SlottedPageView view(page.Data());
            page_rows = view.SlotCount();
            next = view.NextPage();
        }
        else
        {
            MAPSQL_ASSIGN_OR_RETURN(const ReadGuard page, pager_.Read(id, PageType::kColumnBlock));
            page_rows = LoadLe<std::uint32_t>(page.Data().data() + kColumnRowsOffset);
            next = LoadPageId(page.Data().data() + kColumnNextOffset);
        }
        directory.first_rows.push_back(rows);
        directory.pages.push_back(id);
        rows += page_rows;
        id = next;
    }
    if (rows != info.rows)
    {
        return DamagedFile(rows < info.rows ? "a block holds fewer rows than its row group"
                                            : "a block holds more rows than its row group");
    }
    return &directories_.emplace(key, std::move(directory)).first->second;
}

Status TableStore::FreeRowGroup(PageId page)
{
    MAPSQL_ASSIGN_OR_RETURN(const RowGroupInfo info, ReadInfo(page));
    for (std::uint32_t g = 0; g < layout_.groups.size(); ++g)
    {
        PageId id = info.first[g];
        for (std::uint32_t pages = 0; id.IsValid(); ++pages)
        {
            if (pages >= pager_.PageCount())
            {
                return DamagedFile("a block's page chain loops");
            }
            PageId next;
            std::vector<PageId> chains;
            if (layout_.groups[g].format == GroupFormat::kRow)
            {
                MAPSQL_ASSIGN_OR_RETURN(const ReadGuard guard,
                                        pager_.Read(id, PageType::kRowBlock));
                const SlottedPageView view(guard.Data());
                for (std::uint16_t slot = 0; slot < view.SlotCount(); ++slot)
                {
                    MAPSQL_ASSIGN_OR_RETURN(const std::span<const std::byte> record,
                                            view.Get(slot));
                    MAPSQL_RETURN_IF_ERROR(record_formats_[g].FreeOverflow(record, pager_));
                }
                next = view.NextPage();
            }
            else
            {
                MAPSQL_ASSIGN_OR_RETURN(const ReadGuard guard,
                                        pager_.Read(id, PageType::kColumnBlock));
                MAPSQL_ASSIGN_OR_RETURN(const ColumnPage decoded,
                                        ColumnPage::Decode(guard.Data(), group_types_[g]));
                chains = decoded.OverflowChains();
                next = decoded.Next();
            }
            for (const PageId chain : chains)
            {
                MAPSQL_RETURN_IF_ERROR(FreeOverflow(pager_, chain));
            }
            MAPSQL_RETURN_IF_ERROR(pager_.Free(id));
            id = next;
        }
    }
    if (info.bitmap.IsValid())
    {
        MAPSQL_RETURN_IF_ERROR(FreeOverflow(pager_, info.bitmap));
    }
    return pager_.Free(page);
}

Status TableStore::FreeDirectories(bool keep_root)
{
    PageId next;
    {
        MAPSQL_ASSIGN_OR_RETURN(const ReadGuard root, pager_.Read(root_, PageType::kTableRoot));
        next = LoadPageId(root.Data().data() + kTablePageNextOffset);
    }
    for (std::uint32_t pages = 0; next.IsValid(); ++pages)
    {
        if (pages >= pager_.PageCount())
        {
            return DamagedFile("a table's row group directory loops");
        }
        PageId after;
        {
            MAPSQL_ASSIGN_OR_RETURN(const ReadGuard page,
                                    pager_.Read(next, PageType::kTableDirectory));
            after = LoadPageId(page.Data().data() + kTablePageNextOffset);
        }
        MAPSQL_RETURN_IF_ERROR(pager_.Free(next));
        next = after;
    }
    if (!keep_root)
    {
        return pager_.Free(root_);
    }
    MAPSQL_ASSIGN_OR_RETURN(WriteGuard root, pager_.Write(root_, PageType::kTableRoot));
    std::byte *data = root.Data().data();
    std::fill(data + kPageHeaderSize, data + pager_.PageSize(), std::byte{0});
    StorePageId(data + kTablePageNextOffset, PageId::Invalid());
    StorePageId(data + kLastDirectoryOffset, root_);
    return Status::Ok();
}

Status TableStore::Truncate()
{
    totals_.clear();
    directories_.clear();
    MAPSQL_RETURN_IF_ERROR(StartChange());
    for (const PageId page : row_groups_)
    {
        MAPSQL_RETURN_IF_ERROR(FreeRowGroup(page));
    }
    MAPSQL_RETURN_IF_ERROR(FreeDirectories(true));
    row_groups_.clear();
    last_directory_ = root_;
    last_directory_count_ = 0;
    live_rows_ = 0;
    last_rows_ = 0;
    tails_.assign(layout_.groups.size(), std::nullopt);
    return Status::Ok();
}

Status TableStore::Drop()
{
    totals_.clear();
    directories_.clear();
    MAPSQL_RETURN_IF_ERROR(StartChange());
    for (const PageId page : row_groups_)
    {
        MAPSQL_RETURN_IF_ERROR(FreeRowGroup(page));
    }
    MAPSQL_RETURN_IF_ERROR(FreeDirectories(false));
    row_groups_.clear();
    broken_ = Status(ErrorCode::kInternal, "the table was dropped");
    return Status::Ok();
}

} // namespace mapsql
