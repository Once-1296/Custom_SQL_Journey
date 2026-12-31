#include "storage/pager.h"

#include "storage/page_file.h"
#include "support/bytes.h"
#include "support/fault_injecting_file.h"
#include "support/held_sync_file.h"
#include "support/random.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <thread>
#include <vector>

namespace mapsql
{
namespace
{

using test::FaultInjectingFile;
using test::FileOperation;

using Bytes = std::shared_ptr<MemoryFile::Bytes>;

Bytes NewBytes()
{
    return std::make_shared<MemoryFile::Bytes>();
}

std::unique_ptr<Pager> MustCreate(const Bytes &bytes, PagerOptions options = {})
{
    Result<std::unique_ptr<Pager>> pager =
        Pager::Create(std::make_unique<MemoryFile>(bytes), options);
    EXPECT_TRUE(pager.IsOk()) << pager.GetStatus();
    return pager.IsOk() ? std::move(pager).Value() : nullptr;
}

Result<std::unique_ptr<Pager>> Reopen(const Bytes &bytes, PagerOptions options = {})
{
    return Pager::Open(std::make_unique<MemoryFile>(bytes), options);
}

PageId AllocateMarked(Pager &pager, std::uint8_t marker)
{
    Result<WriteGuard> page = pager.Allocate(PageType::kSlotted);
    EXPECT_TRUE(page.IsOk()) << page.GetStatus();
    if (!page.IsOk())
    {
        return PageId();
    }
    page->Data()[kPageHeaderSize] = static_cast<std::byte>(marker);
    return page->Id();
}

int Marker(Pager &pager, PageId id)
{
    Result<ReadGuard> page = pager.Read(id);
    EXPECT_TRUE(page.IsOk()) << page.GetStatus();
    return page.IsOk() ? std::to_integer<int>(page->Data()[kPageHeaderSize]) : -1;
}

TEST(PagerTest, ANewDatabaseHasOnlyItsHeader)
{
    const Bytes bytes = NewBytes();
    const std::unique_ptr<Pager> pager = MustCreate(bytes, {.page_size = 1024});
    EXPECT_EQ(pager->PageSize(), 1024u);
    EXPECT_EQ(pager->PageCount(), 1u);
    EXPECT_EQ(pager->FreePageCount(), 0u);
    EXPECT_EQ(bytes->size(), 1024u);
    EXPECT_EQ(test::Text(std::span(*bytes).subspan(16, 15)), "MapSQL format 2");
}

TEST(PagerTest, PagesAndRootsSurviveReopening)
{
    const Bytes bytes = NewBytes();
    {
        const std::unique_ptr<Pager> pager = MustCreate(bytes);
        const PageId first = AllocateMarked(*pager, 11);
        const PageId second = AllocateMarked(*pager, 22);
        EXPECT_EQ(first, PageId(1));
        EXPECT_EQ(second, PageId(2));
        pager->SetRoot(3, second);
        ASSERT_TRUE(pager->Flush().IsOk());
    }
    Result<std::unique_ptr<Pager>> pager = Reopen(bytes);
    ASSERT_TRUE(pager.IsOk()) << pager.GetStatus();
    EXPECT_EQ((*pager)->PageCount(), 3u);
    EXPECT_EQ((*pager)->Root(3), PageId(2));
    EXPECT_FALSE((*pager)->Root(0).IsValid());
    EXPECT_EQ(Marker(**pager, PageId(1)), 11);
    EXPECT_EQ(Marker(**pager, PageId(2)), 22);
}

TEST(PagerTest, ChangesThatArentFlushedAreLost)
{
    const Bytes bytes = NewBytes();
    {
        const std::unique_ptr<Pager> pager = MustCreate(bytes);
        AllocateMarked(*pager, 1);
    }
    Result<std::unique_ptr<Pager>> pager = Reopen(bytes);
    ASSERT_TRUE(pager.IsOk());
    EXPECT_EQ((*pager)->PageCount(), 1u);
}

TEST(PagerTest, FreedPagesAreReusedBeforeTheFileGrows)
{
    const Bytes bytes = NewBytes();
    const std::unique_ptr<Pager> pager = MustCreate(bytes);
    for (std::uint8_t i = 1; i <= 4; ++i)
    {
        AllocateMarked(*pager, i);
    }
    ASSERT_TRUE(pager->Free(PageId(2)).IsOk());
    ASSERT_TRUE(pager->Free(PageId(4)).IsOk());
    EXPECT_EQ(pager->FreePageCount(), 2u);
    // Last freed, first reused; a reused page comes back zeroed.
    Result<WriteGuard> reused = pager->Allocate(PageType::kOverflow);
    ASSERT_TRUE(reused.IsOk());
    EXPECT_EQ(reused->Id(), PageId(4));
    EXPECT_EQ(GetPageType(reused->Data()), PageType::kOverflow);
    EXPECT_EQ(reused->Data()[kPageHeaderSize], std::byte{0});
    reused->Release();
    EXPECT_EQ(AllocateMarked(*pager, 9), PageId(2));
    EXPECT_EQ(AllocateMarked(*pager, 9), PageId(5));
    EXPECT_EQ(pager->FreePageCount(), 0u);
    EXPECT_EQ(pager->PageCount(), 6u);
}

TEST(PagerTest, TheFreeListSurvivesReopening)
{
    const Bytes bytes = NewBytes();
    {
        const std::unique_ptr<Pager> pager = MustCreate(bytes);
        AllocateMarked(*pager, 1);
        AllocateMarked(*pager, 2);
        ASSERT_TRUE(pager->Free(PageId(1)).IsOk());
        ASSERT_TRUE(pager->Flush().IsOk());
    }
    Result<std::unique_ptr<Pager>> pager = Reopen(bytes);
    ASSERT_TRUE(pager.IsOk()) << pager.GetStatus();
    EXPECT_EQ((*pager)->FreePageCount(), 1u);
    EXPECT_EQ(AllocateMarked(**pager, 3), PageId(1));
}

TEST(PagerTest, FreeingAPageTwiceIsReported)
{
    const std::unique_ptr<Pager> pager = MustCreate(NewBytes());
    const PageId page = AllocateMarked(*pager, 1);
    ASSERT_TRUE(pager->Free(page).IsOk());
    const Status twice = pager->Free(page);
    EXPECT_EQ(twice.Code(), ErrorCode::kCorruption);
    EXPECT_EQ(twice.Message(), "the database file is damaged: page 1 is freed twice");
}

TEST(PagerTest, PageReferencesOutsideTheFileAreReported)
{
    const std::unique_ptr<Pager> pager = MustCreate(NewBytes());
    AllocateMarked(*pager, 1);
    EXPECT_EQ(pager->Read(PageId(0)).GetStatus().Code(), ErrorCode::kCorruption);
    EXPECT_EQ(pager->Read(PageId(2)).GetStatus().Message(),
              "the database file is damaged: it refers to page 2, but has 2 pages");
    EXPECT_EQ(pager->Write(PageId::Invalid()).GetStatus().Code(), ErrorCode::kCorruption);
    EXPECT_EQ(pager->Free(PageId(7)).Code(), ErrorCode::kCorruption);
}

TEST(PagerTest, ReadingAsTheWrongTypeIsReported)
{
    const std::unique_ptr<Pager> pager = MustCreate(NewBytes());
    const PageId page = AllocateMarked(*pager, 1);
    EXPECT_TRUE(pager->Read(page, PageType::kSlotted).IsOk());
    EXPECT_EQ(pager->Read(page, PageType::kOverflow).GetStatus().Message(),
              "the database file is damaged: page 1 should be a overflow page, but is a slotted "
              "page");
}

TEST(PagerTest, ADamagedPageIsReportedWhenRead)
{
    const Bytes bytes = NewBytes();
    {
        const std::unique_ptr<Pager> pager = MustCreate(bytes);
        AllocateMarked(*pager, 1);
        ASSERT_TRUE(pager->Flush().IsOk());
    }
    (*bytes)[kDefaultPageSize + 2000] ^= std::byte{0x40};
    Result<std::unique_ptr<Pager>> pager = Reopen(bytes);
    ASSERT_TRUE(pager.IsOk());
    EXPECT_EQ((*pager)->Read(PageId(1)).GetStatus().Code(), ErrorCode::kCorruption);
}

TEST(PagerTest, APageWrittenInTheWrongPlaceIsReported)
{
    const Bytes bytes = NewBytes();
    {
        const std::unique_ptr<Pager> pager = MustCreate(bytes, {.page_size = 512});
        AllocateMarked(*pager, 1);
        AllocateMarked(*pager, 2);
        ASSERT_TRUE(pager->Flush().IsOk());
    }
    // Page 1's bytes, checksum and all, land where page 2 belongs.
    std::copy_n(bytes->begin() + 512, 512, bytes->begin() + 1024);
    Result<std::unique_ptr<Pager>> pager = Reopen(bytes);
    ASSERT_TRUE(pager.IsOk());
    EXPECT_EQ((*pager)->Read(PageId(2)).GetStatus().Code(), ErrorCode::kCorruption);
    EXPECT_TRUE((*pager)->Read(PageId(1)).IsOk());
}

TEST(PagerTest, CreateChecksItsArguments)
{
    EXPECT_EQ(Pager::Create(std::make_unique<MemoryFile>(), {.page_size = 1000}).GetStatus().Code(),
              ErrorCode::kInvalidArgument);
    EXPECT_EQ(Pager::Create(std::make_unique<MemoryFile>(), {.page_size = 256}).GetStatus().Code(),
              ErrorCode::kInvalidArgument);
    EXPECT_EQ(Pager::Create(std::make_unique<MemoryFile>(), {.cache_pages = 1}).GetStatus().Code(),
              ErrorCode::kInvalidArgument);
    const Bytes bytes = NewBytes();
    MustCreate(bytes);
    EXPECT_EQ(Pager::Create(std::make_unique<MemoryFile>(bytes)).GetStatus().Code(),
              ErrorCode::kAlreadyExists);
}

TEST(PagerTest, EveryPageSizeWorks)
{
    for (std::uint32_t size = kMinPageSize; size <= kMaxPageSize; size *= 2)
    {
        const Bytes bytes = NewBytes();
        {
            const std::unique_ptr<Pager> pager = MustCreate(bytes, {.page_size = size});
            AllocateMarked(*pager, 5);
            ASSERT_TRUE(pager->Flush().IsOk());
        }
        Result<std::unique_ptr<Pager>> pager = Reopen(bytes);
        ASSERT_TRUE(pager.IsOk()) << size << ": " << pager.GetStatus();
        EXPECT_EQ((*pager)->PageSize(), size);
        EXPECT_EQ(Marker(**pager, PageId(1)), 5);
    }
}

class PagerOpenTest : public testing::Test
{
protected:
    void SetUp() override
    {
        const std::unique_ptr<Pager> pager = MustCreate(bytes_, {.page_size = 512});
        AllocateMarked(*pager, 1);
        ASSERT_TRUE(pager->Flush().IsOk());
    }

    Status OpenStatus() { return Reopen(bytes_).GetStatus(); }

    // Rewrites the header's checksum after the test changes it.
    void Reseal()
    {
        std::span<std::byte> page(bytes_->data(), 512);
        StoreLe(page.data(), ComputePageChecksum(PageId(0), page));
    }

    Bytes bytes_ = NewBytes();
};

TEST_F(PagerOpenTest, AnEmptyFileIsNotADatabase)
{
    EXPECT_EQ(Pager::Open(std::make_unique<MemoryFile>()).GetStatus().Message(),
              "the file is empty, not a MapSQL database");
}

TEST_F(PagerOpenTest, ATinyFileIsNotADatabase)
{
    bytes_->resize(100);
    EXPECT_EQ(OpenStatus().Message(), "the file is too small to be a MapSQL database");
}

TEST_F(PagerOpenTest, AnotherKindOfFileIsNotADatabase)
{
    (*bytes_)[16] = std::byte{'X'};
    EXPECT_EQ(OpenStatus().Message(), "the file is not a MapSQL database");
}

TEST_F(PagerOpenTest, ANewerFormatIsNotSupported)
{
    StoreLe(bytes_->data() + 32, std::uint32_t{2});
    Reseal();
    EXPECT_EQ(OpenStatus().Code(), ErrorCode::kNotSupported);
}

TEST_F(PagerOpenTest, AnImpossiblePageSizeIsDamage)
{
    StoreLe(bytes_->data() + 36, std::uint32_t{1000});
    EXPECT_EQ(OpenStatus().Message(),
              "the database file is damaged: the page size 1000 is not valid");
}

TEST_F(PagerOpenTest, ADamagedHeaderIsReported)
{
    (*bytes_)[300] ^= std::byte{1};
    EXPECT_EQ(OpenStatus().Message(), "the database file is damaged: page 0 has a wrong checksum");
}

TEST_F(PagerOpenTest, ATruncatedFileIsReported)
{
    bytes_->resize(600);
    EXPECT_EQ(OpenStatus().Message(), "the database file is damaged: it is truncated");
}

TEST_F(PagerOpenTest, AnInconsistentHeaderIsReported)
{
    StoreLe(bytes_->data() + 48, std::uint32_t{5}); // free pages, but no free list
    Reseal();
    EXPECT_EQ(OpenStatus().Message(),
              "the database file is damaged: the file header is inconsistent");
}

// A database and its log on fault-injecting files over shared bytes, so a test can crash and
// reopen it.
struct Disk
{
    Bytes db = NewBytes();
    Bytes wal = NewBytes();
    std::shared_ptr<FaultInjectingFile> db_file;
    std::shared_ptr<FaultInjectingFile> wal_file;
    FaultInjectingFile *db_faults = nullptr;
    FaultInjectingFile *wal_faults = nullptr;

    std::unique_ptr<File> Db()
    {
        db_file = std::make_shared<FaultInjectingFile>(std::make_unique<MemoryFile>(db));
        db_faults = db_file.get();
        return std::make_unique<test::SharedFile>(db_file);
    }
    std::unique_ptr<File> Wal()
    {
        wal_file = std::make_shared<FaultInjectingFile>(std::make_unique<MemoryFile>(wal));
        wal_faults = wal_file.get();
        return std::make_unique<test::SharedFile>(wal_file);
    }
    // Loses power: whatever wasn't synced may or may not survive, sector by sector (or, without
    // `rng`, is lost). `pager` goes first, doing no I/O on its way out.
    void Crash(std::unique_ptr<Pager> &pager, std::mt19937_64 *rng = nullptr)
    {
        db_faults->FailEverything();
        wal_faults->FailEverything();
        pager.reset();
        ASSERT_TRUE(db_faults->SimulateCrash(rng).IsOk());
        ASSERT_TRUE(wal_faults->SimulateCrash(rng).IsOk());
    }
};

TEST(PagerTest, ACommitSurvivesACrashOnceItReturns)
{
    Disk disk;
    std::unique_ptr<Pager> pager = Pager::Create(disk.Db(), disk.Wal()).Value();
    const PageId page = AllocateMarked(*pager, 7);
    ASSERT_TRUE(pager->Commit().IsOk());
    AllocateMarked(*pager, 8); // never committed
    disk.Crash(pager);
    Result<std::unique_ptr<Pager>> reopened = Pager::Open(disk.Db(), disk.Wal());
    ASSERT_TRUE(reopened.IsOk()) << reopened.GetStatus();
    EXPECT_EQ((*reopened)->PageCount(), 2u);
    EXPECT_EQ(Marker(**reopened, page), 7);
}

TEST(PagerTest, ACommitWhoseLogSyncFailsStopsTheDatabaseUntilReopened)
{
    Disk disk;
    std::unique_ptr<Pager> pager = Pager::Create(disk.Db(), disk.Wal()).Value();
    AllocateMarked(*pager, 7);
    disk.wal_faults->FailOperations(FileOperation::kSync, 1, 1); // after the log header's
    const Status failed = pager->Commit();
    EXPECT_EQ(failed.Code(), ErrorCode::kIoError);
    EXPECT_EQ(failed.Message(), "an I/O error left it unknown whether a commit reached the disk; "
                                "close the database and open it again (injected I/O fault)");
    EXPECT_EQ(pager->Read(PageId(1)).GetStatus(), failed);
    // Recovery decides: here the frames never reached the disk, so the commit didn't happen.
    disk.Crash(pager);
    EXPECT_EQ(Pager::Open(disk.Db(), disk.Wal()).Value()->PageCount(), 1u);
}

TEST(PagerTest, ACommitThatFailsBeforeItsLastFrameCanBeTriedAgain)
{
    Disk disk;
    std::unique_ptr<Pager> pager = Pager::Create(disk.Db(), disk.Wal()).Value();
    AllocateMarked(*pager, 1);
    AllocateMarked(*pager, 2);
    disk.wal_faults->FailOperations(FileOperation::kWrite, 1, 1); // the second frame
    EXPECT_EQ(pager->Commit().Code(), ErrorCode::kIoError);
    EXPECT_TRUE(pager->InTransaction());
    ASSERT_TRUE(pager->Commit().IsOk());
    disk.Crash(pager);
    Result<std::unique_ptr<Pager>> reopened = Pager::Open(disk.Db(), disk.Wal());
    ASSERT_TRUE(reopened.IsOk()) << reopened.GetStatus();
    EXPECT_EQ(Marker(**reopened, PageId(1)), 1);
    EXPECT_EQ(Marker(**reopened, PageId(2)), 2);
}

TEST(PagerTest, ATransactionsFramesGoToTheLogInAFewWrites)
{
    Disk disk;
    std::unique_ptr<Pager> pager = Pager::Create(disk.Db(), disk.Wal()).Value();
    const std::uint64_t before = disk.wal_faults->OperationCount(FileOperation::kWrite);
    for (std::uint8_t i = 1; i <= 10; ++i)
    {
        AllocateMarked(*pager, i);
    }
    ASSERT_TRUE(pager->Commit().IsOk());
    // The log's header, the ten pages together, then the file header with the commit mark alone.
    EXPECT_EQ(disk.wal_faults->OperationCount(FileOperation::kWrite) - before, 3u);
}

TEST(PagerTest, PagesThatLeaveTheCacheBeforeTheirCommitAreReadBackFromTheLog)
{
    // 100 frames: more than wait to be written together, so some are read from the file and
    // some from memory.
    Disk disk;
    std::unique_ptr<Pager> pager = Pager::Create(disk.Db(), disk.Wal(), {.cache_pages = 4}).Value();
    std::vector<PageId> pages;
    for (int i = 1; i <= 100; ++i)
    {
        pages.push_back(AllocateMarked(*pager, static_cast<std::uint8_t>(i)));
    }
    for (int i = 1; i <= 100; ++i)
    {
        EXPECT_EQ(Marker(*pager, pages[static_cast<std::size_t>(i - 1)]), i);
    }
    ASSERT_TRUE(pager->Commit().IsOk());
    disk.Crash(pager);
    pager = Pager::Open(disk.Db(), disk.Wal()).Value();
    for (int i = 1; i <= 100; ++i)
    {
        EXPECT_EQ(Marker(*pager, pages[static_cast<std::size_t>(i - 1)]), i);
    }
}

TEST(PagerTest, PagesThatLeftTheCacheAndWereRolledBackAreForgotten)
{
    Disk disk;
    std::unique_ptr<Pager> pager = Pager::Create(disk.Db(), disk.Wal(), {.cache_pages = 4}).Value();
    const PageId kept = AllocateMarked(*pager, 1);
    ASSERT_TRUE(pager->Commit().IsOk());
    for (int i = 0; i < 10; ++i)
    {
        AllocateMarked(*pager, 2);
    }
    pager->Rollback();
    const PageId next = AllocateMarked(*pager, 3);
    ASSERT_TRUE(pager->Commit().IsOk());
    disk.Crash(pager);
    pager = Pager::Open(disk.Db(), disk.Wal()).Value();
    EXPECT_EQ(pager->PageCount(), 3u);
    EXPECT_EQ(Marker(*pager, kept), 1);
    EXPECT_EQ(Marker(*pager, next), 3);
}

TEST(PagerTest, ACheckpointWritesEachRunOfConsecutivePagesAtOnce)
{
    Disk disk;
    std::unique_ptr<Pager> pager = Pager::Create(disk.Db(), disk.Wal()).Value();
    for (std::uint8_t i = 1; i <= 10; ++i)
    {
        AllocateMarked(*pager, i);
    }
    ASSERT_TRUE(pager->Commit().IsOk());
    const auto writes = [&] { return disk.db_faults->OperationCount(FileOperation::kWrite); };
    std::uint64_t before = writes();
    ASSERT_TRUE(pager->Store()->Checkpoint().IsOk());
    EXPECT_EQ(writes() - before, 1u); // pages 0 to 10
    for (const std::uint32_t id : {2u, 5u, 6u})
    {
        ASSERT_TRUE(pager->Write(PageId(id)).IsOk());
    }
    ASSERT_TRUE(pager->Commit().IsOk());
    before = writes();
    ASSERT_TRUE(pager->Store()->Checkpoint().IsOk());
    EXPECT_EQ(writes() - before, 2u); // page 2, then pages 5 and 6
    pager.reset();
    pager = Pager::Open(std::make_unique<MemoryFile>(disk.db)).Value();
    for (std::uint8_t i = 1; i <= 10; ++i)
    {
        EXPECT_EQ(Marker(*pager, PageId(i)), i);
    }
}

TEST(PagerTest, ClosingCopiesTheLogIntoTheDatabaseFile)
{
    Disk disk;
    {
        std::unique_ptr<Pager> pager = Pager::Create(disk.Db(), disk.Wal()).Value();
        AllocateMarked(*pager, 5);
        ASSERT_TRUE(pager->Commit().IsOk());
        EXPECT_GT(disk.wal->size(), 0u);
    }
    // The database file alone holds everything now.
    EXPECT_EQ(Marker(*Pager::Open(std::make_unique<MemoryFile>(disk.db)).Value(), PageId(1)), 5);
}

TEST(PagerTest, CompactingTakesTheLowestFreePagesAndTheFileEndsAfterTheLastUsedOne)
{
    Disk disk;
    std::unique_ptr<Pager> pager = Pager::Create(disk.Db(), disk.Wal()).Value();
    for (std::uint8_t i = 1; i <= 8; ++i)
    {
        AllocateMarked(*pager, i);
    }
    ASSERT_TRUE(pager->Free(PageId(2)).IsOk());
    ASSERT_TRUE(pager->Free(PageId(5)).IsOk());
    ASSERT_TRUE(pager->Free(PageId(7)).IsOk());
    ASSERT_TRUE(pager->Commit().IsOk());
    // The free list would give 7 first; compacting gives the lowest page.
    ASSERT_TRUE(pager->BeginCompacting().IsOk());
    EXPECT_EQ(AllocateMarked(*pager, 20), PageId(2));
    ASSERT_TRUE(pager->Free(PageId(8)).IsOk());
    ASSERT_TRUE(pager->Free(PageId(6)).IsOk());
    EXPECT_EQ(AllocateMarked(*pager, 21), PageId(5));
    // Pages 6, 7 and 8, all free, were the end of the file: they go.
    ASSERT_TRUE(pager->EndCompacting().IsOk());
    EXPECT_EQ(pager->PageCount(), 6u);
    EXPECT_EQ(pager->FreePageCount(), 0u);
    ASSERT_TRUE(pager->Commit().IsOk());
    // The checkpoint shortens the database file to match.
    ASSERT_TRUE(pager->Store()->Checkpoint().IsOk());
    EXPECT_EQ(disk.db->size(), 6u * pager->PageSize());
    EXPECT_EQ(AllocateMarked(*pager, 22), PageId(6));
    ASSERT_TRUE(pager->Commit().IsOk());
    pager.reset();
    pager = Pager::Open(std::make_unique<MemoryFile>(disk.db)).Value();
    const std::vector<int> markers = {Marker(*pager, PageId(1)), Marker(*pager, PageId(2)),
                                      Marker(*pager, PageId(3)), Marker(*pager, PageId(4)),
                                      Marker(*pager, PageId(5)), Marker(*pager, PageId(6))};
    EXPECT_EQ(markers, (std::vector<int>{1, 20, 3, 4, 21, 22}));
}

TEST(PagerTest, AfterCompactingTheFreePagesAreReusedLowestFirst)
{
    const Bytes bytes = NewBytes();
    const std::unique_ptr<Pager> pager = MustCreate(bytes);
    for (std::uint8_t i = 1; i <= 6; ++i)
    {
        AllocateMarked(*pager, i);
    }
    ASSERT_TRUE(pager->BeginCompacting().IsOk());
    for (const std::uint32_t page : {4u, 2u, 3u})
    {
        ASSERT_TRUE(pager->Free(PageId(page)).IsOk());
    }
    ASSERT_TRUE(pager->EndCompacting().IsOk());
    EXPECT_EQ(pager->PageCount(), 7u); // page 6 is still in use
    ASSERT_TRUE(pager->Commit().IsOk());
    EXPECT_EQ(AllocateMarked(*pager, 9), PageId(2));
    EXPECT_EQ(AllocateMarked(*pager, 9), PageId(3));
    EXPECT_EQ(AllocateMarked(*pager, 9), PageId(4));
    EXPECT_EQ(AllocateMarked(*pager, 9), PageId(7));
}

TEST(PagerTest, RollingBackEndsCompactingAndACommitWaitsForItsEnd)
{
    const Bytes bytes = NewBytes();
    const std::unique_ptr<Pager> pager = MustCreate(bytes);
    for (std::uint8_t i = 1; i <= 4; ++i)
    {
        AllocateMarked(*pager, i);
    }
    ASSERT_TRUE(pager->Commit().IsOk());
    const std::size_t savepoint = pager->Savepoint().Value();
    ASSERT_TRUE(pager->BeginCompacting().IsOk());
    ASSERT_TRUE(pager->Free(PageId(4)).IsOk());
    ASSERT_TRUE(pager->Free(PageId(3)).IsOk());
    ASSERT_TRUE(pager->RollbackTo(savepoint).IsOk());
    EXPECT_FALSE(pager->Compacting());
    EXPECT_EQ(pager->FreePageCount(), 0u);
    EXPECT_EQ(Marker(*pager, PageId(4)), 4);
    EXPECT_EQ(pager->EndCompacting().Code(), ErrorCode::kInternal);
    // The free list isn't written until compacting ends, so a commit before then is refused.
    ASSERT_TRUE(pager->BeginCompacting().IsOk());
    ASSERT_TRUE(pager->Free(PageId(2)).IsOk());
    EXPECT_EQ(pager->Commit().Code(), ErrorCode::kInternal);
    ASSERT_TRUE(pager->EndCompacting().IsOk());
    ASSERT_TRUE(pager->Commit().IsOk());
    EXPECT_EQ(pager->FreePageCount(), 1u);
    EXPECT_EQ(pager->PageCount(), 5u);
}

TEST(PagerTest, ALogFromAnotherDatabaseIsIgnored)
{
    Disk disk;
    Disk other;
    {
        std::unique_ptr<Pager> pager = Pager::Create(disk.Db(), disk.Wal()).Value();
        ASSERT_TRUE(pager->Commit().IsOk());
        std::unique_ptr<Pager> stranger = Pager::Create(other.Db(), other.Wal()).Value();
        AllocateMarked(*stranger, 9);
        ASSERT_TRUE(stranger->Commit().IsOk());
        other.Crash(stranger); // its log keeps the frame
        disk.Crash(pager);
    }
    Result<std::unique_ptr<Pager>> mixed =
        Pager::Open(disk.Db(), std::make_unique<MemoryFile>(other.wal));
    ASSERT_TRUE(mixed.IsOk()) << mixed.GetStatus();
    EXPECT_EQ((*mixed)->PageCount(), 1u);
}

TEST(PagerTest, ReadersSeeTheSnapshotTheyBegan)
{
    std::unique_ptr<Pager> writer = MustCreate(NewBytes());
    const PageId page = AllocateMarked(*writer, 1);
    ASSERT_TRUE(writer->Commit().IsOk());
    std::unique_ptr<Pager> reader = Pager::Connect(writer->Store()).Value();
    ASSERT_TRUE(reader->Begin().IsOk());
    EXPECT_EQ(Marker(*reader, page), 1);
    writer->Write(page).Value().Data()[kPageHeaderSize] = std::byte{2};
    EXPECT_EQ(Marker(*reader, page), 1); // not committed yet
    ASSERT_TRUE(writer->Commit().IsOk());
    EXPECT_EQ(Marker(*reader, page), 1); // committed after the reader's snapshot
    ASSERT_TRUE(reader->Commit().IsOk());
    EXPECT_EQ(reader->Begin().Value(), true); // the next one sees that something changed
    EXPECT_EQ(Marker(*reader, page), 2);
}

TEST(PagerTest, OneConnectionWritesAtATime)
{
    std::unique_ptr<Pager> first = MustCreate(NewBytes());
    std::unique_ptr<Pager> second = Pager::Connect(first->Store()).Value();
    AllocateMarked(*first, 1);
    EXPECT_EQ(second->Allocate(PageType::kSlotted).GetStatus().Message(),
              "the database is locked: another connection is writing to it");
    ASSERT_TRUE(first->Commit().IsOk());
    // Its snapshot predates the commit, so it may not write until it starts again.
    EXPECT_EQ(second->Allocate(PageType::kSlotted).GetStatus().Message(),
              "the database changed since this transaction began; roll back and try again");
    second->Rollback();
    EXPECT_TRUE(second->Allocate(PageType::kSlotted).IsOk());
}

TEST(PagerTest, RollingBackToASavepointRestoresPagesEvenAfterTheyLeftTheCache)
{
    // Two pages of cache: changed pages go to the log as frames all the time.
    std::unique_ptr<Pager> pager = MustCreate(NewBytes(), {.cache_pages = 2});
    std::vector<PageId> pages;
    for (std::uint8_t i = 0; i < 6; ++i)
    {
        pages.push_back(AllocateMarked(*pager, i));
    }
    const std::size_t savepoint = pager->Savepoint().Value();
    for (std::uint8_t i = 0; i < 6; ++i)
    {
        pager->Write(pages[i]).Value().Data()[kPageHeaderSize] = std::byte{99};
    }
    AllocateMarked(*pager, 50);
    EXPECT_EQ(pager->PageCount(), 8u);
    EXPECT_EQ(pager->RollbackTo(savepoint).Value(), true);
    EXPECT_EQ(pager->PageCount(), 7u);
    ASSERT_TRUE(pager->Commit().IsOk());
    for (std::uint8_t i = 0; i < 6; ++i)
    {
        EXPECT_EQ(Marker(*pager, pages[i]), i);
    }
}

// ----- Group commit (the server's): commits whose syncs are deferred ----------------------

// Sets every one of `pages` to `marker` and commits, as one transaction.
void CommitMarkers(Pager &pager, const std::vector<PageId> &pages, std::uint8_t marker)
{
    for (const PageId id : pages)
    {
        pager.Write(id).Value().Data()[kPageHeaderSize] = static_cast<std::byte>(marker);
    }
    ASSERT_TRUE(pager.Commit().IsOk());
}

TEST(PagerTest, ADeferredCommitIsSeenAtOnceButSurvivesACrashOnlyAfterSyncLog)
{
    Disk disk;
    std::unique_ptr<Pager> pager = Pager::Create(disk.Db(), disk.Wal()).Value();
    const PageId page = AllocateMarked(*pager, 1);
    ASSERT_TRUE(pager->Commit().IsOk());
    pager->SetDeferSyncs(true);
    CommitMarkers(*pager, {page}, 2);
    EXPECT_TRUE(pager->Store()->HasUnsyncedCommits());
    EXPECT_EQ(Marker(*pager, page), 2);
    disk.Crash(pager); // before SyncLog: the commit is lost
    pager = Pager::Open(disk.Db(), disk.Wal()).Value();
    EXPECT_EQ(Marker(*pager, page), 1);

    pager->SetDeferSyncs(true);
    CommitMarkers(*pager, {page}, 3);
    ASSERT_TRUE(pager->Store()->SyncLog().IsOk());
    EXPECT_FALSE(pager->Store()->HasUnsyncedCommits());
    disk.Crash(pager); // after it: kept
    EXPECT_EQ(Marker(*Pager::Open(disk.Db(), disk.Wal()).Value(), page), 3);
}

TEST(PagerTest, OneSyncCoversEveryConnectionsDeferredCommits)
{
    std::unique_ptr<Pager> first = MustCreate(NewBytes());
    std::unique_ptr<Pager> second = Pager::Connect(first->Store()).Value();
    first->SetDeferSyncs(true);
    second->SetDeferSyncs(true);
    const std::uint64_t before = first->Store()->LogSyncs();
    AllocateMarked(*first, 1);
    ASSERT_TRUE(first->Commit().IsOk());
    // The second writes after the first's commit, which it sees though it isn't synced yet.
    AllocateMarked(*second, 2);
    ASSERT_TRUE(second->Commit().IsOk());
    AllocateMarked(*first, 3);
    ASSERT_TRUE(first->Commit().IsOk());
    EXPECT_EQ(first->Store()->LogSyncs(), before);
    ASSERT_TRUE(first->Store()->SyncLog().IsOk());
    EXPECT_EQ(first->Store()->LogSyncs(), before + 1);
    ASSERT_TRUE(first->Store()->SyncLog().IsOk()); // nothing waits now
    EXPECT_EQ(first->Store()->LogSyncs(), before + 1);
}

TEST(PagerTest, CommitsGoOnWhileTheLogSyncsAndTheNextSyncCoversThem)
{
    auto wal = std::make_shared<test::HeldSyncFile>();
    std::unique_ptr<Pager> pager = Pager::Create(std::make_unique<MemoryFile>(NewBytes()),
                                                 std::make_unique<test::SharedFile>(wal))
                                       .Value();
    pager->SetDeferSyncs(true);
    const PageId page = AllocateMarked(*pager, 1);
    ASSERT_TRUE(pager->Commit().IsOk());
    PageStore &store = *pager->Store();
    const std::uint64_t first = store.Latest();
    const std::uint64_t syncs = store.LogSyncs();
    EXPECT_LT(store.Durable(), first);

    wal->Hold();
    Result<std::uint64_t> synced = std::uint64_t{0};
    std::thread syncing([&] { synced = store.SyncLog(); });
    wal->WaitForASync();
    // While that sync is on its way, commits go on and are seen at once.
    CommitMarkers(*pager, {page}, 2);
    CommitMarkers(*pager, {page}, 3);
    EXPECT_EQ(Marker(*pager, page), 3);
    EXPECT_LT(store.Durable(), first);
    wal->Release();
    syncing.join();

    // It covered the first commit, which it was made for; the two after it wait for the next.
    ASSERT_TRUE(synced.IsOk()) << synced.GetStatus();
    EXPECT_EQ(*synced, first);
    EXPECT_EQ(store.Durable(), first);
    EXPECT_TRUE(store.HasUnsyncedCommits());
    EXPECT_EQ(store.SyncLog().ValueOr(0), store.Latest());
    EXPECT_FALSE(store.HasUnsyncedCommits());
    EXPECT_EQ(store.LogSyncs(), syncs + 2);
}

TEST(PagerTest, AConnectionThatDoesntDeferSyncsTheLogBeforeItSeesADeferredCommit)
{
    std::unique_ptr<Pager> server = MustCreate(NewBytes());
    std::unique_ptr<Pager> embedded = Pager::Connect(server->Store()).Value();
    server->SetDeferSyncs(true);
    const PageId page = AllocateMarked(*server, 7);
    ASSERT_TRUE(server->Commit().IsOk());
    const std::uint64_t before = server->Store()->LogSyncs();
    ASSERT_TRUE(embedded->Begin().IsOk());
    EXPECT_EQ(server->Store()->LogSyncs(), before + 1);
    EXPECT_FALSE(server->Store()->HasUnsyncedCommits());
    EXPECT_EQ(Marker(*embedded, page), 7);
    // And its own commit syncs, as always.
    embedded->Write(page).Value().Data()[kPageHeaderSize] = std::byte{8};
    ASSERT_TRUE(embedded->Commit().IsOk());
    EXPECT_EQ(server->Store()->LogSyncs(), before + 2);
}

TEST(PagerTest, ACheckpointSyncsDeferredCommitsBeforeCopyingThem)
{
    Disk disk;
    std::unique_ptr<Pager> pager = Pager::Create(disk.Db(), disk.Wal()).Value();
    pager->SetDeferSyncs(true);
    const PageId page = AllocateMarked(*pager, 5);
    ASSERT_TRUE(pager->Commit().IsOk());
    ASSERT_TRUE(pager->Store()->Checkpoint().IsOk());
    EXPECT_FALSE(pager->Store()->HasUnsyncedCommits());
    disk.Crash(pager);
    EXPECT_EQ(Marker(*Pager::Open(disk.Db(), disk.Wal()).Value(), page), 5);
}

TEST(PagerTest, AFailedGroupSyncStopsTheDatabaseAndIsReportedOnce)
{
    Disk disk;
    std::unique_ptr<Pager> pager = Pager::Create(disk.Db(), disk.Wal()).Value();
    pager->SetDeferSyncs(true);
    const PageId page = AllocateMarked(*pager, 1);
    ASSERT_TRUE(pager->Commit().IsOk());
    disk.wal_faults->FailOperations(FileOperation::kSync, 0, 1);
    const Status failed = pager->Store()->SyncLog().GetStatus();
    EXPECT_EQ(failed.Code(), ErrorCode::kIoError);
    EXPECT_EQ(failed.Message(), "an I/O error left it unknown whether a commit reached the disk; "
                                "close the database and open it again (injected I/O fault)");
    EXPECT_TRUE(pager->Store()->SyncLog().IsOk()); // reported once: nothing waits any more
    EXPECT_EQ(pager->Read(page).GetStatus(), failed);
}

TEST(PagerTest, AGroupSyncLostInACheckpointIsReportedBySyncLog)
{
    Disk disk;
    // Every commit starts a checkpoint, whose first step syncs the deferred commits.
    std::unique_ptr<Pager> pager =
        Pager::Create(disk.Db(), disk.Wal(), PagerOptions{512, 16, 1}).Value();
    pager->SetDeferSyncs(true);
    AllocateMarked(*pager, 1);
    disk.wal_faults->FailOperations(FileOperation::kSync, 1, 1); // after the log header's
    ASSERT_TRUE(pager->Commit().IsOk()); // deferred: the checkpoint's failure isn't the commit's
    EXPECT_EQ(pager->Store()->SyncLog().GetStatus().Code(), ErrorCode::kIoError);
}

// Commits whose syncs were deferred, then a crash in which each unsynced sector may or may not
// have reached the disk: recovery finds the commits up to one of them, never a later one
// without an earlier one, and never part of one. Every commit sets all the pages to its number,
// so the pages agree with each other exactly when that holds.
TEST(PagerTest, ACrashBeforeTheGroupSyncKeepsAPrefixOfTheDeferredCommits)
{
    for (std::uint64_t seed = test::TestSeed(); seed < test::TestSeed() + 40; ++seed)
    {
        SCOPED_TRACE(test::DescribeSeed(seed));
        std::mt19937_64 rng(seed);
        Disk disk;
        std::unique_ptr<Pager> pager =
            Pager::Create(disk.Db(), disk.Wal(), PagerOptions{512, 16, 1000}).Value();
        std::vector<PageId> pages;
        for (int i = 0; i < 6; ++i)
        {
            pages.push_back(AllocateMarked(*pager, 1));
        }
        ASSERT_TRUE(pager->Commit().IsOk()); // synced: commit 1
        pager->SetDeferSyncs(true);
        for (std::uint8_t marker = 2; marker <= 9; ++marker)
        {
            CommitMarkers(*pager, pages, marker);
        }
        disk.Crash(pager, &rng);
        Result<std::unique_ptr<Pager>> reopened = Pager::Open(disk.Db(), disk.Wal());
        ASSERT_TRUE(reopened.IsOk()) << reopened.GetStatus();
        const int kept = Marker(**reopened, pages[0]);
        EXPECT_GE(kept, 1);
        EXPECT_LE(kept, 9);
        for (const PageId id : pages)
        {
            EXPECT_EQ(Marker(**reopened, id), kept);
        }
    }
}

TEST(PagerTest, EachHeaderWriteBumpsTheChangeCounter)
{
    const std::unique_ptr<Pager> pager = MustCreate(NewBytes());
    EXPECT_EQ(pager->Header().change_counter, 0u);
    AllocateMarked(*pager, 1);
    ASSERT_TRUE(pager->Flush().IsOk());
    EXPECT_EQ(pager->Header().change_counter, 1u);
    ASSERT_TRUE(pager->Flush().IsOk()); // nothing changed
    EXPECT_EQ(pager->Header().change_counter, 1u);
}

// A random workload of transactions over a Pager, checked against a model of what every page
// should hold, committed and in the transaction. The cache is tiny, so changed pages keep going
// to the log mid-transaction; savepoints come and go; and now and then the machine crashes, each
// unsynced sector surviving or not by chance, and the database must come back as the last commit
// left it. With `inject_faults`, I/O operations also fail at random: a failed page operation
// changes nothing, a failed commit either can be tried again or stops the database, which then
// recovers to the state before or after that commit.
class PagerWorkload
{
public:
    PagerWorkload(std::uint64_t seed, bool inject_faults)
        : rng_(seed), inject_faults_(inject_faults)
    {
        const std::uint32_t sizes[] = {512, 1024, 4096};
        options_.page_size = sizes[Pick(3)];
        options_.cache_pages = 2 + Pick(14);
        options_.checkpoint_frames = 1 + Pick(64);
        Result<std::unique_ptr<Pager>> pager = Pager::Create(disk_.Db(), disk_.Wal(), options_);
        EXPECT_TRUE(pager.IsOk()) << pager.GetStatus();
        pager_ = std::move(pager).Value();
    }

    void Run(std::uint64_t steps)
    {
        for (std::uint64_t step = 0; step < steps && !testing::Test::HasFatalFailure(); ++step)
        {
            if (inject_faults_ && Pick(20) == 0)
            {
                FaultInjectingFile *file = Pick(2) == 0 ? disk_.db_faults : disk_.wal_faults;
                file->FailOperations(static_cast<FileOperation>(Pick(5)), Pick(4), 1 + Pick(3));
            }
            Step();
            ASSERT_EQ(pager_->Cache().PinnedFrameCount(), 0u);
            ASSERT_EQ(pager_->PageCount(), 1 + working_.pages.size() + working_.free.size());
            ASSERT_EQ(pager_->FreePageCount(), working_.free.size());
        }
        ClearFaults();
        ASSERT_TRUE(pager_->Commit().IsOk());
        committed_ = working_;
        CrashAndCheck(true);
    }

private:
    struct State
    {
        std::map<PageId, std::vector<std::byte>> pages; // live pages' bodies
        std::set<PageId> free;
        bool operator==(const State &) const = default;
    };

    std::size_t Pick(std::size_t n)
    {
        return std::uniform_int_distribution<std::size_t>(0, n - 1)(rng_);
    }

    void ClearFaults()
    {
        disk_.db_faults->ClearFaults();
        disk_.wal_faults->ClearFaults();
    }

    PageId RandomPage()
    {
        auto it = working_.pages.begin();
        std::advance(it, static_cast<std::ptrdiff_t>(Pick(working_.pages.size())));
        return it->first;
    }

    // Checks the outcome of an operation that may hit an injected fault.
    bool Succeeded(const Status &status)
    {
        if (status.IsOk())
        {
            return true;
        }
        EXPECT_TRUE(inject_faults_) << status;
        EXPECT_EQ(status.Code(), ErrorCode::kIoError) << status;
        return false;
    }

    // The model's transaction is gone: back to the last commit.
    void ForgetTransaction()
    {
        working_ = committed_;
        savepoints_.clear();
    }

    void Step()
    {
        const std::size_t choice = Pick(100);
        if (working_.pages.empty() || (choice < 22 && working_.pages.size() < 300))
        {
            Result<WriteGuard> page = pager_->Allocate(PageType::kSlotted);
            if (!Succeeded(page.GetStatus()))
            {
                return;
            }
            const PageId id = page->Id();
            ASSERT_FALSE(working_.pages.contains(id));
            if (!working_.free.erase(id))
            {
                ASSERT_EQ(id.Value(), 1 + working_.pages.size() + working_.free.size());
            }
            std::vector<std::byte> body =
                test::RandomBytes(rng_, options_.page_size - kPageHeaderSize);
            std::ranges::copy(body, page->Data().begin() + kPageHeaderSize);
            working_.pages[id] = std::move(body);
        }
        else if (choice < 32)
        {
            const PageId id = RandomPage();
            if (Succeeded(pager_->Free(id)))
            {
                working_.pages.erase(id);
                working_.free.insert(id);
            }
        }
        else if (choice < 55)
        {
            const PageId id = RandomPage();
            Result<WriteGuard> page = pager_->Write(id, PageType::kSlotted);
            if (!Succeeded(page.GetStatus()))
            {
                return;
            }
            std::vector<std::byte> &body = working_.pages[id];
            const std::size_t offset = Pick(body.size());
            const std::vector<std::byte> patch =
                test::RandomBytes(rng_, std::min<std::size_t>(1 + Pick(64), body.size() - offset));
            std::ranges::copy(patch, body.begin() + static_cast<std::ptrdiff_t>(offset));
            std::ranges::copy(patch, page->Data().begin() +
                                         static_cast<std::ptrdiff_t>(kPageHeaderSize + offset));
        }
        else if (choice < 75)
        {
            const PageId id = RandomPage();
            Result<ReadGuard> page = pager_->Read(id, PageType::kSlotted);
            if (Succeeded(page.GetStatus()))
            {
                ASSERT_TRUE(
                    std::ranges::equal(page->Data().subspan(kPageHeaderSize), working_.pages[id]))
                    << "page " << id;
            }
        }
        else if (choice < 80)
        {
            Result<std::size_t> number = pager_->Savepoint();
            if (Succeeded(number.GetStatus()))
            {
                ASSERT_EQ(*number, savepoints_.size());
                savepoints_.push_back(working_);
            }
        }
        else if (choice < 85 && !savepoints_.empty())
        {
            const std::size_t number = Pick(savepoints_.size());
            Result<bool> undone = pager_->RollbackTo(number);
            if (Succeeded(undone.GetStatus()))
            {
                working_ = savepoints_[number];
                savepoints_.resize(number + 1);
            }
            else
            {
                ASSERT_FALSE(pager_->InTransaction()); // it rolled everything back instead
                ForgetTransaction();
            }
        }
        else if (choice < 87 && !savepoints_.empty())
        {
            const std::size_t number = Pick(savepoints_.size());
            pager_->Release(number);
            savepoints_.resize(number);
        }
        else if (choice < 94)
        {
            Commit();
        }
        else if (choice < 97)
        {
            pager_->Rollback();
            ForgetTransaction();
        }
        else
        {
            CrashAndCheck(false);
        }
    }

    void Commit()
    {
        const Status status = pager_->Commit();
        if (Succeeded(status))
        {
            committed_ = working_;
            savepoints_.clear();
            return;
        }
        if (pager_->InTransaction())
        {
            return; // the last frame wasn't written: the transaction goes on
        }
        // The store stopped: recovery decides whether the commit happened.
        ASSERT_FALSE(pager_->Store()->Failure().IsOk());
        const State before = committed_;
        disk_.Crash(pager_, &rng_);
        ClearFaults();
        Reopen();
        const State found = Read();
        ASSERT_TRUE(found == before || found == working_)
            << "the database recovered to neither the state before the commit nor after it";
        committed_ = found;
        ForgetTransaction();
    }

    // Crashes (or, with `clean`, closes) and checks that the last commit is what comes back.
    void CrashAndCheck(bool clean)
    {
        if (clean)
        {
            pager_.reset();
        }
        else
        {
            disk_.Crash(pager_, &rng_);
        }
        ClearFaults();
        Reopen();
        ForgetTransaction();
        ASSERT_TRUE(Read() == committed_) << "the last commit didn't survive";
    }

    void Reopen()
    {
        Result<std::unique_ptr<Pager>> pager = Pager::Open(disk_.Db(), disk_.Wal(), options_);
        ASSERT_TRUE(pager.IsOk()) << pager.GetStatus();
        pager_ = std::move(pager).Value();
    }

    // The database as the pager has it, read without faults.
    State Read()
    {
        State state;
        for (std::uint32_t i = 1; i < pager_->PageCount(); ++i)
        {
            Result<ReadGuard> page = pager_->Read(PageId(i));
            EXPECT_TRUE(page.IsOk()) << page.GetStatus();
            if (!page.IsOk())
            {
                return state;
            }
            if (GetPageType(page->Data()) == PageType::kFree)
            {
                state.free.insert(PageId(i));
            }
            else
            {
                const std::span<const std::byte> body = page->Data().subspan(kPageHeaderSize);
                state.pages[PageId(i)] = std::vector<std::byte>(body.begin(), body.end());
            }
        }
        pager_->Rollback();
        return state;
    }

    std::mt19937_64 rng_;
    bool inject_faults_;
    PagerOptions options_;
    Disk disk_;
    std::unique_ptr<Pager> pager_;
    State committed_;
    State working_;
    std::vector<State> savepoints_; // the model's state at each savepoint
};

TEST(PagerModelTest, RandomOperationsMatchAModel)
{
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    for (std::uint64_t round = 0; round < 10; ++round)
    {
        PagerWorkload(seed + round, false).Run(5000 * test::TestScale());
        ASSERT_FALSE(testing::Test::HasFailure()) << "round " << round;
    }
}

TEST(PagerModelTest, IoErrorsNeverLoseOrDamageCommittedData)
{
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    for (std::uint64_t round = 0; round < 10; ++round)
    {
        PagerWorkload(seed + round, true).Run(5000 * test::TestScale());
        ASSERT_FALSE(testing::Test::HasFailure()) << "round " << round;
    }
}

} // namespace
} // namespace mapsql
