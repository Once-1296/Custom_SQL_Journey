#include "table/table_store.h"

#include "support/random.h"
#include "support/random_values.h"

#include <gtest/gtest.h>

#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>

namespace mapsql
{
namespace
{

using Rows = std::map<std::uint64_t, std::vector<Value>>; // by row ID

std::vector<std::uint32_t> AllColumns(std::size_t count)
{
    std::vector<std::uint32_t> columns(count);
    for (std::size_t i = 0; i < count; ++i)
    {
        columns[i] = static_cast<std::uint32_t>(i);
    }
    return columns;
}

Rows ScanAll(TableStore &store, std::span<const std::uint32_t> columns)
{
    Rows rows;
    const Status status = store.Scan(columns,
                                     [&](RowId id, std::span<const Value> values)
                                     {
                                         rows[id.Value()] =
                                             std::vector<Value>(values.begin(), values.end());
                                         return Status::Ok();
                                     });
    EXPECT_TRUE(status.IsOk()) << status;
    return rows;
}

// Tables are made with MapSQL 2.0's wide records or the compact ones, either of which a file
// can hold; reopening reads the version back from the table's root page.
RecordVersion RandomRecordVersion(std::mt19937_64 &rng)
{
    return rng() % 2 == 0 ? RecordVersion::kCompact : RecordVersion::kWide;
}

// The same, read the way scans read: each row group straight into vectors, reused for the next.
Rows ScanIntoVectors(TableStore &store, std::span<const std::uint32_t> columns,
                     std::span<const LogicalType> types)
{
    std::vector<Vector> vectors;
    for (const std::uint32_t column : columns)
    {
        vectors.emplace_back(types[column]);
    }
    std::vector<Vector *> out;
    for (Vector &vector : vectors)
    {
        out.push_back(&vector);
    }
    Rows rows;
    std::vector<RowId> ids;
    for (std::uint32_t group = 0; group < store.RowGroupCount(); ++group)
    {
        const Status status = store.ReadRowGroupInto(group, columns, out, ids);
        EXPECT_TRUE(status.IsOk()) << status;
        for (std::size_t r = 0; r < ids.size(); ++r)
        {
            std::vector<Value> &row = rows[ids[r].Value()];
            for (const Vector &vector : vectors)
            {
                row.push_back(vector.GetValue(r));
            }
        }
    }
    return rows;
}

// A pager over an in-memory file that can be closed and opened again.
class Disk
{
public:
    explicit Disk(std::uint32_t page_size, std::size_t cache_pages = 64)
        : options_{page_size, cache_pages}
    {
        pager_ = Pager::Create(std::make_unique<MemoryFile>(bytes_), options_).Value();
    }

    Pager &Get() { return *pager_; }

    void Reopen()
    {
        ASSERT_TRUE(pager_->Flush().IsOk());
        pager_.reset();
        Result<std::unique_ptr<Pager>> pager =
            Pager::Open(std::make_unique<MemoryFile>(bytes_), options_);
        ASSERT_TRUE(pager.IsOk()) << pager.GetStatus();
        pager_ = std::move(pager).Value();
    }

private:
    std::shared_ptr<MemoryFile::Bytes> bytes_ = std::make_shared<MemoryFile::Bytes>();
    PagerOptions options_;
    std::unique_ptr<Pager> pager_;
};

const std::vector<LogicalType> kTypes = {LogicalType::BigInt(), LogicalType::Text(),
                                         LogicalType::Boolean()};

std::vector<Value> Row(std::int64_t id, std::string text, bool flag)
{
    return {Value::BigInt(id), Value::Text(std::move(text)), Value::Boolean(flag)};
}

Layout WithRowGroupSize(Layout layout, std::uint32_t size)
{
    layout.row_group_size = size;
    return layout;
}

TEST(TableStoreTest, RowsGetConsecutiveIdsAndReadBack)
{
    Disk disk(512);
    auto store = TableStore::Create(disk.Get(), kTypes, WithRowGroupSize(RowLayout(3), 4)).Value();
    for (std::int64_t i = 0; i < 10; ++i)
    {
        Result<RowId> id = store->Append(Row(i, "row " + std::to_string(i), i % 2 == 0));
        ASSERT_TRUE(id.IsOk()) << id.GetStatus();
        EXPECT_EQ(id->Value(), static_cast<std::uint64_t>(i));
    }
    EXPECT_EQ(store->RowGroupCount(), 3u);
    EXPECT_EQ(store->LiveRowCount(), 10u);
    std::vector<Value> row;
    ASSERT_TRUE(store->Get(RowId(7), AllColumns(3), row).IsOk());
    EXPECT_EQ(row, Row(7, "row 7", false));
    const std::uint32_t projection[] = {2, 0};
    ASSERT_TRUE(store->Get(RowId(9), projection, row).IsOk());
    EXPECT_EQ(row, (std::vector<Value>{Value::Boolean(false), Value::BigInt(9)}));
}

TEST(TableStoreTest, DeletedRowsDisappear)
{
    Disk disk(512);
    auto store = TableStore::Create(disk.Get(), kTypes, BuiltInLayout("column", 3).Value()).Value();
    for (std::int64_t i = 0; i < 5; ++i)
    {
        ASSERT_TRUE(store->Append(Row(i, "x", true)).IsOk());
    }
    ASSERT_TRUE(store->Delete(RowId(1)).IsOk());
    ASSERT_TRUE(store->Delete(RowId(3)).IsOk());
    EXPECT_EQ(store->Delete(RowId(3)).Code(), ErrorCode::kNotFound);
    EXPECT_EQ(store->Delete(RowId(5)).Code(), ErrorCode::kNotFound);
    EXPECT_EQ(store->LiveRowCount(), 3u);
    const Rows rows = ScanAll(*store, AllColumns(3));
    EXPECT_EQ(rows.size(), 3u);
    EXPECT_TRUE(rows.contains(0) && rows.contains(2) && rows.contains(4));
    std::vector<Value> row;
    EXPECT_EQ(store->Get(RowId(1), AllColumns(3), row).Message(), "there is no row 1");
    EXPECT_FALSE(store->IsLive(RowId(3)).Value());
    EXPECT_TRUE(store->IsLive(RowId(4)).Value());
}

TEST(TableStoreTest, RowsSurviveReopening)
{
    Disk disk(1024);
    PageId root;
    {
        auto store =
            TableStore::Create(disk.Get(), kTypes, BuiltInLayout("pax", 3).Value()).Value();
        root = store->Root();
        for (std::int64_t i = 0; i < 300; ++i)
        {
            ASSERT_TRUE(
                store->Append(Row(i, std::string(static_cast<std::size_t>(i % 50), 'z'), false))
                    .IsOk());
        }
        ASSERT_TRUE(store->Delete(RowId(42)).IsOk());
    }
    disk.Reopen();
    auto store =
        TableStore::Open(disk.Get(), root, kTypes, BuiltInLayout("pax", 3).Value()).Value();
    EXPECT_EQ(store->LiveRowCount(), 299u);
    const Rows rows = ScanAll(*store, AllColumns(3));
    EXPECT_EQ(rows.size(), 299u);
    EXPECT_EQ(rows.at(299), Row(299, std::string(49, 'z'), false));
    // Appending continues where it stopped, in the half-full last page.
    Result<RowId> id = store->Append(Row(300, "next", true));
    ASSERT_TRUE(id.IsOk());
    EXPECT_EQ(id->Value(), 300u);
}

TEST(TableStoreTest, CompactRecordsTakeLessRoomThanWideOnes)
{
    // The same rows with MapSQL 2.0's 8-byte entries for each TEXT and with 4-byte ones.
    Disk disk(4096);
    const std::vector<LogicalType> types = {LogicalType::BigInt(), LogicalType::Text(),
                                            LogicalType::Text(), LogicalType::Text()};
    const auto pages_for = [&](RecordVersion version)
    {
        Pager &pager = disk.Get();
        const std::uint32_t before = pager.PageCount() - pager.FreePageCount();
        auto store = TableStore::Create(pager, types, RowLayout(4), version).Value();
        for (std::int64_t i = 0; i < 5000; ++i)
        {
            EXPECT_TRUE(store
                            ->Append(std::vector<Value>{Value::BigInt(i),
                                                        Value::Text("name " + std::to_string(i)),
                                                        Value::Text("Pune"), Value::Text("ok")})
                            .IsOk());
        }
        EXPECT_EQ(store->GetRecordVersion(), version);
        return pager.PageCount() - pager.FreePageCount() - before;
    };
    const std::uint32_t wide = pages_for(RecordVersion::kWide);
    const std::uint32_t compact = pages_for(RecordVersion::kCompact);
    // Rows of 1 + 8 + 3 * 8 + 15 bytes or so against 1 + 8 + 3 * 4 + 15: a quarter fewer pages.
    EXPECT_LT(compact * 100, wide * 80) << compact << " pages against " << wide;
}

TEST(TableStoreTest, RecordsAsBigAsTheirPageKeepTheirValues)
{
    // A compact entry's offsets and lengths reach 32 KiB, so pages up to that use them and
    // 64 KiB pages keep wide ones. Four values of just under a quarter page fill a record.
    for (const std::uint32_t page_size : {32768u, 65536u})
    {
        SCOPED_TRACE(page_size);
        Disk disk(page_size);
        const std::vector<LogicalType> types(4, LogicalType::Text());
        auto store = TableStore::Create(disk.Get(), types, RowLayout(4)).Value();
        EXPECT_EQ(store->GetRecordVersion(),
                  page_size == 32768 ? RecordVersion::kCompact : RecordVersion::kWide);
        std::vector<Value> row;
        for (char letter = 'a'; letter < 'e'; ++letter)
        {
            row.push_back(Value::Text(std::string(page_size / 4 - 100, letter)));
        }
        const std::uint32_t pages = disk.Get().PageCount();
        const RowId id = store->Append(row).Value();
        // The row group's page and its row page: no overflow page.
        EXPECT_LE(disk.Get().PageCount() - pages, 2u);
        std::vector<Value> read;
        const std::vector<std::uint32_t> all = {0, 1, 2, 3};
        ASSERT_TRUE(store->Get(id, all, read).IsOk());
        EXPECT_EQ(read, row);
    }
}

TEST(TableStoreTest, TheDirectoryGrowsPastItsRootPage)
{
    // 512-byte pages: the root lists 118 row groups, each directory page 122 more.
    Disk disk(512);
    const std::vector<LogicalType> types = {LogicalType::Integer()};
    const Layout layout = WithRowGroupSize(RowLayout(1), 1);
    PageId root;
    {
        auto store = TableStore::Create(disk.Get(), types, layout).Value();
        root = store->Root();
        for (std::int32_t i = 0; i < 400; ++i)
        {
            ASSERT_TRUE(store->Append(std::vector<Value>{Value::Integer(i)}).IsOk());
        }
    }
    disk.Reopen();
    auto store = TableStore::Open(disk.Get(), root, types, layout).Value();
    EXPECT_EQ(store->RowGroupCount(), 400u);
    std::vector<Value> row;
    ASSERT_TRUE(store->Get(RowId(399), AllColumns(1), row).IsOk());
    EXPECT_EQ(row[0], Value::Integer(399));
    ASSERT_TRUE(store->Append(std::vector<Value>{Value::Integer(400)}).IsOk());
    EXPECT_EQ(ScanAll(*store, AllColumns(1)).size(), 401u);
}

TEST(TableStoreTest, TruncateAndDropGiveEveryPageBack)
{
    Disk disk(512);
    auto store = TableStore::Create(disk.Get(), kTypes, BuiltInLayout("column", 3).Value()).Value();
    for (std::int64_t i = 0; i < 100; ++i)
    {
        ASSERT_TRUE(store->Append(Row(i, std::string(3000, 'x'), true)).IsOk()); // overflow chains
        if (i % 3 == 0)
        {
            ASSERT_TRUE(store->Delete(RowId(static_cast<std::uint64_t>(i))).IsOk());
        }
    }
    ASSERT_TRUE(store->Truncate().IsOk());
    EXPECT_EQ(store->LiveRowCount(), 0u);
    EXPECT_TRUE(ScanAll(*store, AllColumns(3)).empty());
    // Only the root is still in use.
    EXPECT_EQ(disk.Get().FreePageCount() + 2, disk.Get().PageCount());
    ASSERT_TRUE(store->Append(Row(1, "again", false)).IsOk());
    ASSERT_TRUE(store->Drop().IsOk());
    EXPECT_EQ(disk.Get().FreePageCount() + 1, disk.Get().PageCount());
}

// The columns of `a` that differ from `b`'s, as Table::Update finds them.
std::vector<std::uint32_t> Changed(const std::vector<Value> &a, const std::vector<Value> &b)
{
    std::vector<std::uint32_t> changed;
    for (std::uint32_t i = 0; i < a.size(); ++i)
    {
        if (!(a[i] == b[i]))
        {
            changed.push_back(i);
        }
    }
    return changed;
}

// Replace changes a row where it is, keeping its ID, whenever its new values fit: any value of a
// row-format group whose new record fits its page, and fixed-size values of column-format groups.
// A changed text in column format can't be (its bytes would move), and Replace changes nothing.
TEST(TableStoreTest, ReplaceChangesARowWhereItIsWhenItCan)
{
    for (const char *name : {"row", "column", "pax"})
    {
        SCOPED_TRACE(name);
        Disk disk(512);
        auto store = TableStore::Create(disk.Get(), kTypes, BuiltInLayout(name, 3).Value()).Value();
        for (std::int64_t i = 0; i < 40; ++i)
        {
            ASSERT_TRUE(store->Append(Row(i, "row " + std::to_string(i), false)).IsOk());
        }
        const std::uint32_t pages = disk.Get().PageCount();
        // Fixed-size values: in place in every layout.
        const std::vector<Value> flagged = Row(1000, "row 7", true);
        EXPECT_TRUE(store->Replace(RowId(7), flagged, std::vector<std::uint32_t>{0, 2}).Value());
        std::vector<Value> got;
        ASSERT_TRUE(store->Get(RowId(7), AllColumns(3), got).IsOk());
        EXPECT_EQ(got, flagged);
        // A text no longer than before: in place in row format only. (A longer one fits only if
        // its page has room left, and appends fill row pages.)
        const std::vector<Value> renamed = Row(1000, "ROW 7", true);
        const bool row_format = std::string_view(name) == "row";
        EXPECT_EQ(store->Replace(RowId(7), renamed, Changed(renamed, flagged)).Value(), row_format);
        ASSERT_TRUE(store->Get(RowId(7), AllColumns(3), got).IsOk());
        EXPECT_EQ(got, row_format ? renamed : flagged);
        // No row was added, and every other row is as it was.
        EXPECT_EQ(store->LiveRowCount(), 40u);
        EXPECT_EQ(disk.Get().PageCount(), pages);
        const Rows rows = ScanAll(*store, AllColumns(3));
        for (std::int64_t i = 0; i < 40; ++i)
        {
            if (i != 7)
            {
                EXPECT_EQ(rows.at(static_cast<std::uint64_t>(i)),
                          Row(i, "row " + std::to_string(i), false));
            }
        }
        EXPECT_EQ(
            store->Replace(RowId(99), flagged, std::vector<std::uint32_t>{0}).GetStatus().Code(),
            ErrorCode::kNotFound);
    }
}

// A record that grows past what its page has left, or values moving in and out of overflow
// chains: Replace either changes the row or nothing, and no page is lost along the way.
TEST(TableStoreTest, ReplaceFreesWhatTheOldRecordHeld)
{
    Disk disk(512);
    auto store = TableStore::Create(disk.Get(), kTypes, RowLayout(3)).Value();
    for (std::int64_t i = 0; i < 20; ++i)
    {
        ASSERT_TRUE(store->Append(Row(i, "short", false)).IsOk());
    }
    std::vector<Value> current = Row(3, "short", false);
    for (int round = 0; round < 30; ++round)
    {
        const std::size_t length = round % 3 == 0 ? 3000 : round % 3 == 1 ? 100 : 5;
        const std::vector<Value> next =
            Row(3, std::string(length, static_cast<char>('a' + round % 26)), round % 2 == 0);
        const bool replaced = store->Replace(RowId(3), next, Changed(next, current)).Value();
        std::vector<Value> got;
        ASSERT_TRUE(store->Get(RowId(3), AllColumns(3), got).IsOk());
        EXPECT_EQ(got, replaced ? next : current) << round;
        if (replaced)
        {
            current = next;
        }
    }
    ASSERT_TRUE(store->Drop().IsOk());
    EXPECT_EQ(disk.Get().FreePageCount() + 1, disk.Get().PageCount());
}

TEST(TableStoreTest, ATablesRecordVersionOutlastsTruncateAndReopening)
{
    for (const RecordVersion version : {RecordVersion::kWide, RecordVersion::kCompact})
    {
        Disk disk(4096);
        const std::vector<LogicalType> types = {LogicalType::BigInt(), LogicalType::Text()};
        PageId root;
        {
            auto store = TableStore::Create(disk.Get(), types, RowLayout(2), version).Value();
            root = store->Root();
            ASSERT_TRUE(
                store->Append(std::vector<Value>{Value::BigInt(1), Value::Text("a")}).IsOk());
            ASSERT_TRUE(store->Truncate().IsOk());
            ASSERT_TRUE(
                store->Append(std::vector<Value>{Value::BigInt(2), Value::Text("b")}).IsOk());
            ASSERT_TRUE(disk.Get().Flush().IsOk());
        }
        disk.Reopen();
        auto store = TableStore::Open(disk.Get(), root, types, RowLayout(2)).Value();
        EXPECT_EQ(store->GetRecordVersion(), version);
        EXPECT_EQ(ScanAll(*store, AllColumns(2)),
                  (Rows{{0, {Value::BigInt(2), Value::Text("b")}}}));
    }
}

int CountPages(Pager &pager, PageType type)
{
    int count = 0;
    for (std::uint32_t id = 1; id < pager.PageCount(); ++id)
    {
        count += GetPageType(pager.Read(PageId(id)).Value().Data()) == type ? 1 : 0;
    }
    return count;
}

TEST(TableStoreTest, ValuesOverAnEighthOfAPageMoveToOverflowChainsInColumnFormat)
{
    Disk disk(4096);
    const std::vector<LogicalType> types = {LogicalType::Text()};
    auto store = TableStore::Create(disk.Get(), types, BuiltInLayout("column", 1).Value()).Value();
    ASSERT_TRUE(store->Append(std::vector<Value>{Value::Text(std::string(512, 'a'))}).IsOk());
    EXPECT_EQ(CountPages(disk.Get(), PageType::kOverflow), 0);
    ASSERT_TRUE(store->Append(std::vector<Value>{Value::Text(std::string(513, 'b'))}).IsOk());
    EXPECT_EQ(CountPages(disk.Get(), PageType::kOverflow), 1);
}

TEST(TableStoreTest, ValuesOverAQuarterOfAPageMoveToOverflowChains)
{
    Disk disk(4096);
    const std::vector<LogicalType> types = {LogicalType::Text()};
    auto store = TableStore::Create(disk.Get(), types, RowLayout(1)).Value();
    // A quarter of the largest cell (4060 bytes) is 1015: a value that long stays in its row.
    ASSERT_TRUE(store->Append(std::vector<Value>{Value::Text(std::string(1015, 'a'))}).IsOk());
    EXPECT_EQ(CountPages(disk.Get(), PageType::kOverflow), 0);
    ASSERT_TRUE(store->Append(std::vector<Value>{Value::Text(std::string(1016, 'b'))}).IsOk());
    EXPECT_EQ(CountPages(disk.Get(), PageType::kOverflow), 1);
}

TEST(TableStoreTest, ARowOfManyShortValuesStaysInItsPage)
{
    // Forty 30-byte texts make a row of about 1,600 bytes, over a quarter page; moving them out
    // would cost a page each, so none moves.
    Disk disk(4096);
    const std::vector<LogicalType> types(40, LogicalType::Text());
    auto store = TableStore::Create(disk.Get(), types, RowLayout(40)).Value();
    const std::vector<Value> row(40, Value::Text(std::string(30, 'v')));
    for (int i = 0; i < 10; ++i)
    {
        ASSERT_TRUE(store->Append(row).IsOk());
    }
    EXPECT_EQ(CountPages(disk.Get(), PageType::kOverflow), 0);
}

TEST(TableStoreTest, ALayoutThatCantFitIsRejected)
{
    std::vector<LogicalType> types(70, LogicalType::BigInt());
    EXPECT_EQ(
        TableStore::CheckLayoutFits(types, BuiltInLayout("column", 70).Value(), 512).Message(),
        "invalid layout: it has 70 column groups, but with 512-byte pages a table can have at "
        "most 60");
    EXPECT_TRUE(
        TableStore::CheckLayoutFits(types, BuiltInLayout("column", 70).Value(), 1024).IsOk());
    EXPECT_EQ(
        TableStore::CheckLayoutFits(types, RowLayout(70), 512).Message(),
        "invalid layout: a row of column group 0 takes at least 569 bytes, more than a page of "
        "512 bytes holds; split the group or use a bigger page size");
    EXPECT_EQ(TableStore::CheckLayoutFits(types, BuiltInLayout("pax", 70).Value(), 512).Code(),
              ErrorCode::kInvalidArgument);
}

TEST(TableStoreTest, AFailedAppendStopsFurtherChanges)
{
    Disk disk(512, 4);
    auto store = TableStore::Create(disk.Get(), kTypes, RowLayout(3)).Value();
    // Pin every frame, so the append can't get the pages it needs.
    std::vector<WriteGuard> pinned;
    for (int i = 0; i < 4; ++i)
    {
        pinned.push_back(disk.Get().Allocate(PageType::kSlotted).Value());
    }
    EXPECT_EQ(store->Append(Row(1, "a", true)).GetStatus().Code(), ErrorCode::kResourceExhausted);
    pinned.clear();
    const Status refused = store->Append(Row(2, "b", true)).GetStatus();
    EXPECT_EQ(refused.Code(), ErrorCode::kResourceExhausted);
    EXPECT_NE(refused.Message().find("until the database is reopened"), std::string::npos);
}

// The core promise of layout maps: whatever the layout, the same rows read back the same way.
// Each round stores one random table in all four layouts (a random hybrid one included), deletes
// the same rows from each, reopens the file, and compares every way of reading the rows. Dropping
// the table must then free every page.
TEST(LayoutEquivalenceTest, EveryLayoutReadsBackTheSameRows)
{
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    std::mt19937_64 rng(seed);
    const auto pick = [&](std::size_t low, std::size_t high)
    { return std::uniform_int_distribution<std::size_t>(low, high)(rng); };
    for (std::uint64_t round = 0; round < 25 * test::TestScale(); ++round)
    {
        std::vector<LogicalType> types;
        for (std::size_t c = pick(1, 8); c > 0; --c)
        {
            types.push_back(test::RandomType(rng));
        }
        const auto row_group_size =
            static_cast<std::uint32_t>(pick(1, 3) == 1 ? pick(1, 5) : pick(20, 400));
        std::vector<std::vector<Value>> rows;
        for (std::size_t n = pick(0, 500); n > 0; --n)
        {
            rows.push_back(test::RandomRow(rng, types));
        }
        std::set<std::uint64_t> deleted;
        for (std::size_t i = 0; i < rows.size(); ++i)
        {
            if (pick(0, 4) == 0)
            {
                deleted.insert(i);
            }
        }
        Rows expected;
        for (std::size_t i = 0; i < rows.size(); ++i)
        {
            if (!deleted.contains(i))
            {
                expected[i] = rows[i];
            }
        }
        std::vector<std::uint32_t> projection = AllColumns(types.size());
        std::shuffle(projection.begin(), projection.end(), rng);
        projection.resize(pick(1, types.size()));

        std::vector<Layout> layouts;
        for (const char *name : {"row", "column", "pax"})
        {
            Layout layout = BuiltInLayout(name, types.size()).Value();
            layout.row_group_size = row_group_size;
            for (std::size_t c = 0; c < types.size() && layout.kind != LayoutKind::kRow; ++c)
            {
                layout.encodings[c] = pick(0, 1) == 0 ? Encoding::kDict : Encoding::kPlain;
            }
            layouts.push_back(layout);
        }
        layouts.push_back(test::RandomHybridLayout(rng, types.size(), row_group_size));

        const std::uint32_t page_size = std::array<std::uint32_t, 3>{512, 1024, 4096}[pick(0, 2)];
        for (const Layout &layout : layouts)
        {
            SCOPED_TRACE("round " + std::to_string(round) + ", " +
                         std::string(LayoutKindName(layout.kind)) + " layout, " +
                         std::to_string(page_size) + "-byte pages");
            Disk disk(page_size, 16);
            PageId root;
            {
                Result<std::unique_ptr<TableStore>> created =
                    TableStore::Create(disk.Get(), types, layout, RandomRecordVersion(rng));
                ASSERT_TRUE(created.IsOk()) << created.GetStatus();
                std::unique_ptr<TableStore> store = std::move(created).Value();
                root = store->Root();
                for (std::size_t i = 0; i < rows.size(); ++i)
                {
                    Result<RowId> id = store->Append(rows[i]);
                    ASSERT_TRUE(id.IsOk()) << id.GetStatus();
                    ASSERT_EQ(id->Value(), i);
                }
                for (const std::uint64_t id : deleted)
                {
                    ASSERT_TRUE(store->Delete(RowId(id)).IsOk());
                }
            }
            disk.Reopen();
            std::unique_ptr<TableStore> store =
                TableStore::Open(disk.Get(), root, types, layout).Value();
            ASSERT_EQ(store->LiveRowCount(), expected.size());
            ASSERT_EQ(ScanAll(*store, AllColumns(types.size())), expected);
            ASSERT_EQ(ScanIntoVectors(*store, AllColumns(types.size()), types), expected);
            const Rows projected = ScanAll(*store, projection);
            ASSERT_EQ(ScanIntoVectors(*store, projection, types), projected);
            ASSERT_EQ(projected.size(), expected.size());
            for (const auto &[id, values] : projected)
            {
                for (std::size_t k = 0; k < projection.size(); ++k)
                {
                    ASSERT_EQ(values[k], expected.at(id)[projection[k]]) << "row " << id;
                }
            }
            for (std::size_t probe = 0; probe < 20 && !rows.empty(); ++probe)
            {
                const std::uint64_t id = pick(0, rows.size() - 1);
                std::vector<Value> row;
                const Status got = store->Get(RowId(id), AllColumns(types.size()), row);
                if (deleted.contains(id))
                {
                    ASSERT_EQ(got.Code(), ErrorCode::kNotFound);
                }
                else
                {
                    ASSERT_TRUE(got.IsOk()) << got;
                    ASSERT_EQ(row, rows[id]) << "row " << id;
                }
            }
            ASSERT_TRUE(store->Drop().IsOk());
            ASSERT_EQ(disk.Get().FreePageCount() + 1, disk.Get().PageCount()) << "pages leaked";
        }
    }
}

// Random appends, deletes, reads, truncates and reopenings, checked against a map of the rows.
TEST(TableStoreModelTest, RandomOperationsMatchAModel)
{
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    std::mt19937_64 rng(seed);
    const auto pick = [&](std::size_t low, std::size_t high)
    { return std::uniform_int_distribution<std::size_t>(low, high)(rng); };
    for (std::uint64_t round = 0; round < 6; ++round)
    {
        std::vector<LogicalType> types;
        for (std::size_t c = pick(1, 6); c > 0; --c)
        {
            types.push_back(test::RandomType(rng));
        }
        Layout layout =
            test::RandomHybridLayout(rng, types.size(), static_cast<std::uint32_t>(pick(3, 70)));
        Disk disk(1024, 8);
        PageId root;
        std::unique_ptr<TableStore> store =
            TableStore::Create(disk.Get(), types, layout, RandomRecordVersion(rng)).Value();
        root = store->Root();
        Rows model;
        std::uint64_t next_id = 0;
        for (std::uint64_t step = 0; step < 3000 * test::TestScale(); ++step)
        {
            const std::size_t choice = pick(0, 99);
            if (choice < 55 || model.empty())
            {
                std::vector<Value> row = test::RandomRow(rng, types);
                Result<RowId> id = store->Append(row);
                ASSERT_TRUE(id.IsOk()) << id.GetStatus();
                ASSERT_EQ(id->Value(), next_id++);
                model[id->Value()] = std::move(row);
            }
            else if (choice < 70)
            {
                auto it = model.begin();
                std::advance(it, static_cast<std::ptrdiff_t>(pick(0, model.size() - 1)));
                ASSERT_TRUE(store->Delete(RowId(it->first)).IsOk());
                model.erase(it);
            }
            else if (choice < 75)
            {
                // Several rows at once, in any order, now and then one that isn't live: those
                // before it go, as one by one, and it fails.
                std::vector<RowId> ids;
                for (std::size_t n = pick(1, 40); n > 0; --n)
                {
                    ids.push_back(RowId(pick(0, next_id + 1)));
                }
                if (pick(0, 1) == 0)
                {
                    std::sort(ids.begin(), ids.end());
                }
                std::set<std::uint64_t> seen;
                std::size_t live = 0;
                while (live < ids.size() && model.contains(ids[live].Value()) &&
                       seen.insert(ids[live].Value()).second)
                {
                    ++live;
                }
                const Status deleted = store->DeleteMany(ids);
                for (std::size_t i = 0; i < live; ++i)
                {
                    model.erase(ids[i].Value());
                }
                if (live == ids.size())
                {
                    ASSERT_TRUE(deleted.IsOk()) << deleted;
                }
                else
                {
                    ASSERT_EQ(deleted.Code(), ErrorCode::kNotFound);
                    // A failed change leaves the store refusing others until a rollback; start
                    // again from the file as it is.
                    store.reset();
                    disk.Reopen();
                    store = TableStore::Open(disk.Get(), root, types, layout).Value();
                }
            }
            else if (choice < 82)
            {
                // Replaced in place, or (when it can't be) not at all.
                auto it = model.begin();
                std::advance(it, static_cast<std::ptrdiff_t>(pick(0, model.size() - 1)));
                std::vector<Value> row = test::RandomRow(rng, types);
                for (std::size_t c = 0; c < row.size(); ++c)
                {
                    if (pick(0, 2) == 0)
                    {
                        row[c] = it->second[c]; // some columns keep their value
                    }
                }
                Result<bool> replaced =
                    store->Replace(RowId(it->first), row, Changed(row, it->second));
                ASSERT_TRUE(replaced.IsOk()) << replaced.GetStatus();
                if (*replaced)
                {
                    it->second = std::move(row);
                }
            }
            else if (choice < 92)
            {
                const std::uint64_t id = pick(0, next_id - 1);
                std::vector<Value> row;
                const Status got = store->Get(RowId(id), AllColumns(types.size()), row);
                if (model.contains(id))
                {
                    ASSERT_TRUE(got.IsOk()) << got;
                    ASSERT_EQ(row, model[id]);
                }
                else
                {
                    ASSERT_EQ(got.Code(), ErrorCode::kNotFound);
                }
            }
            else if (choice < 94)
            {
                ASSERT_EQ(ScanAll(*store, AllColumns(types.size())), model);
            }
            else if (choice < 96)
            {
                // Live rows in any order, some twice, read straight into vectors as an index
                // scan reads them: the same values as Get gives.
                std::vector<RowId> ids;
                for (std::size_t n = pick(1, 30); n > 0; --n)
                {
                    auto it = model.begin();
                    std::advance(it, static_cast<std::ptrdiff_t>(pick(0, model.size() - 1)));
                    ids.push_back(RowId(it->first));
                }
                if (pick(0, 1) == 0)
                {
                    std::sort(ids.begin(), ids.end());
                }
                std::vector<std::uint32_t> columns;
                for (std::uint32_t c = 0; c < types.size(); ++c)
                {
                    if (pick(0, 2) != 0)
                    {
                        columns.push_back(c);
                    }
                }
                std::vector<Vector> vectors;
                for (const std::uint32_t c : columns)
                {
                    vectors.emplace_back(types[c]);
                }
                std::vector<Vector *> out;
                for (Vector &vector : vectors)
                {
                    out.push_back(&vector);
                }
                const Status read = store->GetInto(ids, columns, out);
                ASSERT_TRUE(read.IsOk()) << read;
                for (std::size_t i = 0; i < ids.size(); ++i)
                {
                    for (std::size_t k = 0; k < columns.size(); ++k)
                    {
                        ASSERT_EQ(vectors[k].GetValue(i), model[ids[i].Value()][columns[k]])
                            << "row " << ids[i].Value() << ", column " << columns[k];
                    }
                }
                // A row that isn't live: kNotFound.
                ids.push_back(RowId(next_id + 5));
                EXPECT_EQ(store->GetInto(ids, columns, out).Code(), ErrorCode::kNotFound);
            }
            else if (choice < 99)
            {
                store.reset();
                disk.Reopen();
                store = TableStore::Open(disk.Get(), root, types, layout).Value();
            }
            else
            {
                ASSERT_TRUE(store->Truncate().IsOk());
                model.clear();
                next_id = 0;
            }
            ASSERT_EQ(store->LiveRowCount(), model.size());
            ASSERT_EQ(disk.Get().Cache().PinnedFrameCount(), 0u);
        }
    }
}

} // namespace
} // namespace mapsql
