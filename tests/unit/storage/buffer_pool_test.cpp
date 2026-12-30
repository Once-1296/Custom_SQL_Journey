#include "storage/buffer_pool.h"

#include "support/expect_assert.h"
#include "support/fault_injecting_file.h"

#include <gtest/gtest.h>

#include <atomic>
#include <memory>
#include <thread>
#include <vector>

namespace mapsql
{
namespace
{

using test::FaultInjectingFile;
using test::FileOperation;

constexpr std::uint32_t kPageSize = 512;

// A page file holding pages 1 to `pages`, each with its number in the byte after the header.
class BufferPoolTest : public testing::Test
{
protected:
    void SetUp() override
    {
        auto file = std::make_unique<FaultInjectingFile>(std::make_unique<MemoryFile>(bytes_));
        faults_ = file.get();
        file_ = std::make_unique<PageFile>(std::move(file), kPageSize);
        std::vector<std::byte> page(kPageSize);
        for (std::uint32_t id = 1; id <= 8; ++id)
        {
            SetPageType(page, PageType::kSlotted);
            page[kPageHeaderSize] = static_cast<std::byte>(id);
            ASSERT_TRUE(file_->WritePage(PageId(id), page).IsOk());
        }
    }

    // What the file holds in the marker byte of page `id`.
    int MarkerOnDisk(std::uint32_t id)
    {
        std::vector<std::byte> page(kPageSize);
        EXPECT_TRUE(file_->ReadPage(PageId(id), page).IsOk());
        return std::to_integer<int>(page[kPageHeaderSize]);
    }

    std::shared_ptr<MemoryFile::Bytes> bytes_ = std::make_shared<MemoryFile::Bytes>();
    FaultInjectingFile *faults_ = nullptr;
    std::unique_ptr<PageFile> file_;
};

TEST_F(BufferPoolTest, APageIsReadOnceAndThenServedFromMemory)
{
    BufferPool pool(*file_, 4);
    for (int i = 0; i < 3; ++i)
    {
        Result<ReadGuard> page = pool.FetchRead(PageId(2));
        ASSERT_TRUE(page.IsOk()) << page.GetStatus();
        EXPECT_EQ(page->Data()[kPageHeaderSize], std::byte{2});
        EXPECT_EQ(page->Id(), PageId(2));
    }
    EXPECT_EQ(pool.Stats().misses, 1u);
    EXPECT_EQ(pool.Stats().hits, 2u);
    EXPECT_EQ(pool.PinnedFrameCount(), 0u);
}

TEST_F(BufferPoolTest, AChangedPageIsWrittenBackWhenItIsEvicted)
{
    BufferPool pool(*file_, 2);
    {
        Result<WriteGuard> page = pool.FetchWrite(PageId(1));
        ASSERT_TRUE(page.IsOk());
        page->Data()[kPageHeaderSize] = std::byte{99};
    }
    EXPECT_EQ(MarkerOnDisk(1), 1); // still only in memory
    ASSERT_TRUE(pool.FetchRead(PageId(2)).IsOk());
    ASSERT_TRUE(pool.FetchRead(PageId(3)).IsOk());
    EXPECT_FALSE(pool.IsCached(PageId(1)));
    EXPECT_EQ(MarkerOnDisk(1), 99);
    EXPECT_EQ(pool.Stats().writes, 1u);
}

TEST_F(BufferPoolTest, ClockGivesARecentlyUsedPageASecondChance)
{
    BufferPool pool(*file_, 3);
    for (std::uint32_t id : {1u, 2u, 3u, 4u})
    {
        ASSERT_TRUE(pool.FetchRead(PageId(id)).IsOk());
    }
    // Page 4 took page 1's frame. Using page 2 again sets its second-chance bit, so the next
    // eviction passes it over and takes page 3.
    ASSERT_TRUE(pool.FetchRead(PageId(2)).IsOk());
    ASSERT_TRUE(pool.FetchRead(PageId(5)).IsOk());
    EXPECT_FALSE(pool.IsCached(PageId(1)));
    EXPECT_TRUE(pool.IsCached(PageId(2)));
    EXPECT_FALSE(pool.IsCached(PageId(3)));
    EXPECT_TRUE(pool.IsCached(PageId(4)));
    EXPECT_TRUE(pool.IsCached(PageId(5)));
    EXPECT_EQ(pool.Stats().evictions, 2u);
}

TEST_F(BufferPoolTest, PinnedPagesAreNeverEvicted)
{
    BufferPool pool(*file_, 2);
    Result<ReadGuard> pinned = pool.FetchRead(PageId(1));
    ASSERT_TRUE(pinned.IsOk());
    for (std::uint32_t id = 2; id <= 8; ++id)
    {
        ASSERT_TRUE(pool.FetchRead(PageId(id)).IsOk());
    }
    EXPECT_TRUE(pool.IsCached(PageId(1)));
    EXPECT_EQ(pinned->Data()[kPageHeaderSize], std::byte{1});
}

TEST_F(BufferPoolTest, WhenEveryFrameIsPinnedAFetchFails)
{
    BufferPool pool(*file_, 2);
    Result<ReadGuard> first = pool.FetchRead(PageId(1));
    Result<ReadGuard> second = pool.FetchRead(PageId(2));
    ASSERT_TRUE(first.IsOk() && second.IsOk());
    const Result<ReadGuard> third = pool.FetchRead(PageId(3));
    EXPECT_EQ(third.GetStatus().Code(), ErrorCode::kResourceExhausted);
    second->Release();
    EXPECT_TRUE(pool.FetchRead(PageId(3)).IsOk());
}

TEST_F(BufferPoolTest, FetchNewDoesntReadTheFile)
{
    BufferPool pool(*file_, 2);
    Result<WriteGuard> page = pool.FetchNew(PageId(20));
    ASSERT_TRUE(page.IsOk());
    for (const std::byte byte : page->Data())
    {
        ASSERT_EQ(byte, std::byte{0});
    }
    EXPECT_EQ(pool.Stats().misses, 0u);
    EXPECT_EQ(faults_->OperationCount(FileOperation::kRead), 0u);
}

TEST_F(BufferPoolTest, FetchNewClearsACachedPage)
{
    BufferPool pool(*file_, 2);
    ASSERT_TRUE(pool.FetchRead(PageId(3)).IsOk());
    Result<WriteGuard> page = pool.FetchNew(PageId(3));
    ASSERT_TRUE(page.IsOk());
    EXPECT_EQ(page->Data()[kPageHeaderSize], std::byte{0});
}

TEST_F(BufferPoolTest, FlushAllWritesEveryChangedPage)
{
    BufferPool pool(*file_, 4);
    for (std::uint32_t id : {1u, 2u})
    {
        Result<WriteGuard> page = pool.FetchWrite(PageId(id));
        ASSERT_TRUE(page.IsOk());
        page->Data()[kPageHeaderSize] = static_cast<std::byte>(id + 40);
    }
    ASSERT_TRUE(pool.FetchRead(PageId(3)).IsOk());
    ASSERT_TRUE(pool.FlushAll().IsOk());
    EXPECT_EQ(pool.Stats().writes, 2u);
    EXPECT_EQ(MarkerOnDisk(1), 41);
    EXPECT_EQ(MarkerOnDisk(2), 42);
    ASSERT_TRUE(pool.FlushAll().IsOk());
    EXPECT_EQ(pool.Stats().writes, 2u); // nothing left to write
}

TEST_F(BufferPoolTest, AFailedReadLeavesThePoolUsable)
{
    BufferPool pool(*file_, 2);
    faults_->FailOperations(FileOperation::kRead, 0, 1);
    EXPECT_EQ(pool.FetchRead(PageId(1)).GetStatus().Code(), ErrorCode::kIoError);
    EXPECT_FALSE(pool.IsCached(PageId(1)));
    EXPECT_TRUE(pool.FetchRead(PageId(1)).IsOk());
    EXPECT_TRUE(pool.FetchRead(PageId(2)).IsOk());
    EXPECT_EQ(pool.PinnedFrameCount(), 0u);
}

// A parallel scan's workers: eight threads fetching pages 1 to 8 through four frames, so that
// pages are read, shared and evicted while other threads hold and wait for them.
TEST_F(BufferPoolTest, WhileSharedThreadsReadTheSamePagesAtOnce)
{
    PageFile plain(std::make_unique<MemoryFile>(bytes_), kPageSize); // thread-safe reads
    BufferPool pool(plain, 4);
    pool.SetShared(true);
    constexpr int kThreads = 8;
    constexpr int kFetches = 2000;
    std::atomic<int> wrong = 0;
    std::atomic<int> failed = 0;
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t)
    {
        threads.emplace_back(
            [&, t]
            {
                for (int i = 0; i < kFetches; ++i)
                {
                    const std::uint32_t id = 1 + static_cast<std::uint32_t>((i * 7 + t) % 8);
                    Result<ReadGuard> page = pool.FetchRead(PageId(id));
                    if (!page.IsOk())
                    {
                        // Every frame pinned by other threads at once: allowed, and rare.
                        failed += page.GetStatus().Code() == ErrorCode::kResourceExhausted ? 0 : 1;
                        continue;
                    }
                    wrong += page->Data()[kPageHeaderSize] == static_cast<std::byte>(id) ? 0 : 1;
                }
            });
    }
    for (std::thread &thread : threads)
    {
        thread.join();
    }
    pool.SetShared(false);
    EXPECT_EQ(wrong, 0);
    EXPECT_EQ(failed, 0);
    EXPECT_EQ(pool.PinnedFrameCount(), 0u);
    EXPECT_GT(pool.Stats().misses, 4u);
    EXPECT_LE(pool.Stats().hits + pool.Stats().misses, std::uint64_t{kThreads} * kFetches);
}

TEST_F(BufferPoolTest, WhileSharedAFailedReadLeavesThePoolUsable)
{
    BufferPool pool(*file_, 2);
    pool.SetShared(true);
    faults_->FailOperations(FileOperation::kRead, 0, 1);
    EXPECT_EQ(pool.FetchRead(PageId(1)).GetStatus().Code(), ErrorCode::kIoError);
    EXPECT_FALSE(pool.IsCached(PageId(1)));
    EXPECT_TRUE(pool.FetchRead(PageId(1)).IsOk());
    EXPECT_TRUE(pool.FetchRead(PageId(1)).IsOk());
    pool.SetShared(false);
    EXPECT_EQ(pool.Stats().misses, 2u);
    EXPECT_EQ(pool.Stats().hits, 1u);
    EXPECT_EQ(pool.PinnedFrameCount(), 0u);
}

TEST_F(BufferPoolTest, AFailedWriteBackKeepsTheChangeInMemory)
{
    BufferPool pool(*file_, 1);
    {
        Result<WriteGuard> page = pool.FetchWrite(PageId(1));
        ASSERT_TRUE(page.IsOk());
        page->Data()[kPageHeaderSize] = std::byte{77};
    }
    faults_->FailOperations(FileOperation::kWrite, 0, 1);
    EXPECT_EQ(pool.FetchRead(PageId(2)).GetStatus().Code(), ErrorCode::kIoError);
    ASSERT_TRUE(pool.IsCached(PageId(1)));
    EXPECT_EQ(MarkerOnDisk(1), 1);
    ASSERT_TRUE(pool.FlushAll().IsOk());
    EXPECT_EQ(MarkerOnDisk(1), 77);
}

TEST_F(BufferPoolTest, ADamagedPageIsReported)
{
    (*bytes_)[3 * kPageSize + 100] ^= std::byte{1};
    BufferPool pool(*file_, 2);
    const Result<ReadGuard> page = pool.FetchRead(PageId(3));
    EXPECT_EQ(page.GetStatus().Code(), ErrorCode::kCorruption);
    EXPECT_EQ(page.GetStatus().Message(),
              "the database file is damaged: page 3 has a wrong checksum");
}

TEST_F(BufferPoolTest, GuardsMoveTheirPin)
{
    BufferPool pool(*file_, 2);
    Result<ReadGuard> fetched = pool.FetchRead(PageId(1));
    ASSERT_TRUE(fetched.IsOk());
    ReadGuard guard = std::move(fetched).Value();
    ReadGuard moved = std::move(guard);
    EXPECT_FALSE(guard.IsValid()); // NOLINT(bugprone-use-after-move): checking the moved-from state
    EXPECT_TRUE(moved.IsValid());
    EXPECT_EQ(pool.PinnedFrameCount(), 1u);
    ReadGuard assigned;
    assigned = std::move(moved);
    EXPECT_EQ(pool.PinnedFrameCount(), 1u);
    assigned.Release();
    EXPECT_FALSE(assigned.IsValid());
    EXPECT_EQ(pool.PinnedFrameCount(), 0u);
}

TEST_F(BufferPoolTest, SeveralReadGuardsCanShareAPage)
{
    BufferPool pool(*file_, 2);
    Result<ReadGuard> first = pool.FetchRead(PageId(1));
    Result<ReadGuard> second = pool.FetchRead(PageId(1));
    ASSERT_TRUE(first.IsOk() && second.IsOk());
    EXPECT_EQ(first->Data().data(), second->Data().data());
    EXPECT_EQ(pool.PinnedFrameCount(), 1u);
}

using BufferPoolDeathTest = BufferPoolTest;

TEST_F(BufferPoolDeathTest, AWriteGuardExcludesReadGuards)
{
    BufferPool pool(*file_, 2);
    Result<WriteGuard> writer = pool.FetchWrite(PageId(1));
    ASSERT_TRUE(writer.IsOk());
    MAPSQL_EXPECT_ASSERT_FAILURE(static_cast<void>(pool.FetchRead(PageId(1))));
}

TEST_F(BufferPoolDeathTest, AReadGuardExcludesAWriteGuard)
{
    BufferPool pool(*file_, 2);
    Result<ReadGuard> reader = pool.FetchRead(PageId(1));
    ASSERT_TRUE(reader.IsOk());
    MAPSQL_EXPECT_ASSERT_FAILURE(static_cast<void>(pool.FetchWrite(PageId(1))));
}

} // namespace
} // namespace mapsql
