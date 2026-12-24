#include "storage/pager.h"

#include "storage/page_file.h"
#include "support/bytes.h"
#include "support/fault_injecting_file.h"
#include "support/random.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <memory>
#include <random>
#include <set>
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

TEST(PagerTest, TheHeaderIsWrittenOnlyAfterThePagesItCountsAreSynced)
{
    const Bytes bytes = NewBytes();
    auto file = std::make_unique<FaultInjectingFile>(std::make_unique<MemoryFile>(bytes));
    FaultInjectingFile &faults = *file;
    Result<std::unique_ptr<Pager>> created = Pager::Create(std::move(file));
    ASSERT_TRUE(created.IsOk());
    Pager &pager = **created;
    AllocateMarked(pager, 1);
    faults.FailOperations(FileOperation::kSync, 0, 1);
    EXPECT_EQ(pager.Flush().Code(), ErrorCode::kIoError);
    // The sync between the data pages and the header failed, so the header wasn't rewritten.
    Result<std::unique_ptr<Pager>> reopened = Reopen(bytes);
    ASSERT_TRUE(reopened.IsOk());
    EXPECT_EQ((*reopened)->PageCount(), 1u);
    // Trying again succeeds.
    ASSERT_TRUE(pager.Flush().IsOk());
    EXPECT_EQ(Reopen(bytes).Value()->PageCount(), 2u);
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

// A random workload over a Pager, checked against a map of what every page should hold.
// With `inject_faults`, I/O operations fail at random; a failed operation must change nothing,
// and once the faults stop, everything must still match.
class PagerWorkload
{
public:
    PagerWorkload(std::uint64_t seed, bool inject_faults)
        : rng_(seed), inject_faults_(inject_faults)
    {
        const std::uint32_t sizes[] = {512, 1024, 4096};
        options_.page_size = sizes[Pick(3)];
        options_.cache_pages = 2 + Pick(14);
        auto file = MakeFile();
        Result<std::unique_ptr<Pager>> pager = Pager::Create(std::move(file), options_);
        EXPECT_TRUE(pager.IsOk()) << pager.GetStatus();
        pager_ = std::move(pager).Value();
    }

    void Run(std::uint64_t steps)
    {
        for (std::uint64_t step = 0; step < steps && !testing::Test::HasFatalFailure(); ++step)
        {
            if (inject_faults_ && Pick(20) == 0)
            {
                faults_->FailOperations(static_cast<FileOperation>(Pick(5)), Pick(4), 1 + Pick(3));
            }
            Step();
            ASSERT_EQ(pager_->Cache().PinnedFrameCount(), 0u);
            ASSERT_EQ(pager_->PageCount(), 1 + pages_.size() + free_.size());
            ASSERT_EQ(pager_->FreePageCount(), free_.size());
        }
        faults_->ClearFaults();
        ASSERT_TRUE(pager_->Flush().IsOk());
        ReopenAndCheck();
    }

private:
    std::size_t Pick(std::size_t n)
    {
        return std::uniform_int_distribution<std::size_t>(0, n - 1)(rng_);
    }

    std::unique_ptr<File> MakeFile()
    {
        auto file = std::make_unique<FaultInjectingFile>(std::make_unique<MemoryFile>(bytes_));
        faults_ = file.get();
        return file;
    }

    PageId RandomPage()
    {
        auto it = pages_.begin();
        std::advance(it, static_cast<std::ptrdiff_t>(Pick(pages_.size())));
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

    void Step()
    {
        const std::size_t choice = Pick(100);
        if (pages_.empty() || (choice < 25 && pages_.size() < 300))
        {
            Result<WriteGuard> page = pager_->Allocate(PageType::kSlotted);
            if (!Succeeded(page.GetStatus()))
            {
                return;
            }
            const PageId id = page->Id();
            ASSERT_FALSE(pages_.contains(id));
            if (!free_.erase(id))
            {
                ASSERT_EQ(id.Value(), 1 + pages_.size() + free_.size());
            }
            std::vector<std::byte> body =
                test::RandomBytes(rng_, options_.page_size - kPageHeaderSize);
            std::ranges::copy(body, page->Data().begin() + kPageHeaderSize);
            pages_[id] = std::move(body);
        }
        else if (choice < 40)
        {
            const PageId id = RandomPage();
            if (Succeeded(pager_->Free(id)))
            {
                pages_.erase(id);
                free_.insert(id);
            }
        }
        else if (choice < 70)
        {
            const PageId id = RandomPage();
            Result<WriteGuard> page = pager_->Write(id, PageType::kSlotted);
            if (!Succeeded(page.GetStatus()))
            {
                return;
            }
            std::vector<std::byte> &body = pages_[id];
            const std::size_t offset = Pick(body.size());
            const std::vector<std::byte> patch =
                test::RandomBytes(rng_, std::min<std::size_t>(1 + Pick(64), body.size() - offset));
            std::ranges::copy(patch, body.begin() + static_cast<std::ptrdiff_t>(offset));
            std::ranges::copy(patch, page->Data().begin() +
                                         static_cast<std::ptrdiff_t>(kPageHeaderSize + offset));
        }
        else if (choice < 95)
        {
            const PageId id = RandomPage();
            Result<ReadGuard> page = pager_->Read(id, PageType::kSlotted);
            if (Succeeded(page.GetStatus()))
            {
                ASSERT_TRUE(std::ranges::equal(page->Data().subspan(kPageHeaderSize), pages_[id]))
                    << "page " << id;
            }
        }
        else if (choice < 98)
        {
            static_cast<void>(Succeeded(pager_->Flush()));
        }
        else if (Succeeded(pager_->Flush()))
        {
            ReopenAndCheck();
        }
    }

    void ReopenAndCheck()
    {
        pager_.reset();
        Result<std::unique_ptr<Pager>> pager = Pager::Open(MakeFile(), options_);
        while (!pager.IsOk())
        {
            ASSERT_TRUE(Succeeded(pager.GetStatus()) || inject_faults_);
            faults_->ClearFaults();
            pager = Pager::Open(MakeFile(), options_);
        }
        pager_ = std::move(pager).Value();
        ASSERT_EQ(pager_->PageCount(), 1 + pages_.size() + free_.size());
        faults_->ClearFaults();
        for (const auto &[id, body] : pages_)
        {
            Result<ReadGuard> page = pager_->Read(id, PageType::kSlotted);
            ASSERT_TRUE(page.IsOk()) << page.GetStatus();
            ASSERT_TRUE(std::ranges::equal(page->Data().subspan(kPageHeaderSize), body))
                << "page " << id;
        }
    }

    std::mt19937_64 rng_;
    bool inject_faults_;
    PagerOptions options_;
    std::shared_ptr<MemoryFile::Bytes> bytes_ = std::make_shared<MemoryFile::Bytes>();
    FaultInjectingFile *faults_ = nullptr;
    std::unique_ptr<Pager> pager_;
    std::map<PageId, std::vector<std::byte>> pages_; // live pages' bodies
    std::set<PageId> free_;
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

TEST(PagerModelTest, IoErrorsNeverLoseOrDamageData)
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
