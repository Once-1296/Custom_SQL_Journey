#include "storage/overflow.h"

#include "support/bytes.h"
#include "support/random.h"

#include <gtest/gtest.h>

#include <memory>
#include <random>

namespace mapsql
{
namespace
{

class OverflowTest : public testing::Test
{
protected:
    void SetUp() override
    {
        Result<std::unique_ptr<Pager>> pager =
            Pager::Create(std::make_unique<MemoryFile>(), {.page_size = 512, .cache_pages = 4});
        ASSERT_TRUE(pager.IsOk());
        pager_ = std::move(pager).Value();
    }

    std::unique_ptr<Pager> pager_;
    std::mt19937_64 rng_{test::TestSeed()};
};

TEST_F(OverflowTest, ValuesOfAnySizeRoundTrip)
{
    const std::size_t capacity = OverflowCapacity(512);
    for (const std::size_t size : {std::size_t{1}, capacity - 1, capacity, capacity + 1,
                                   3 * capacity + 5, std::size_t{100000}})
    {
        const std::uint32_t pages_before = pager_->PageCount();
        const std::vector<std::byte> data = test::RandomBytes(rng_, size);
        Result<PageId> first = WriteOverflow(*pager_, data);
        ASSERT_TRUE(first.IsOk()) << first.GetStatus();
        EXPECT_EQ(pager_->PageCount() - pages_before, (size + capacity - 1) / capacity) << size;
        Result<std::vector<std::byte>> back = ReadOverflow(*pager_, *first, size);
        ASSERT_TRUE(back.IsOk()) << back.GetStatus();
        EXPECT_EQ(*back, data) << size;
    }
}

TEST_F(OverflowTest, FreeingAChainFreesEveryPage)
{
    Result<PageId> first = WriteOverflow(*pager_, test::RandomBytes(rng_, 2000));
    ASSERT_TRUE(first.IsOk());
    ASSERT_TRUE(FreeOverflow(*pager_, *first).IsOk());
    EXPECT_EQ(pager_->FreePageCount(), 5u);
    EXPECT_EQ(pager_->FreePageCount() + 1, pager_->PageCount());
}

TEST_F(OverflowTest, RewriteReplacesTheBytesInPlace)
{
    const std::vector<std::byte> before = test::RandomBytes(rng_, 1000);
    const std::vector<std::byte> after = test::RandomBytes(rng_, 1000);
    Result<PageId> first = WriteOverflow(*pager_, before);
    ASSERT_TRUE(first.IsOk());
    const std::uint32_t pages = pager_->PageCount();
    ASSERT_TRUE(RewriteOverflow(*pager_, *first, after).IsOk());
    EXPECT_EQ(pager_->PageCount(), pages);
    EXPECT_EQ(ReadOverflow(*pager_, *first, 1000).Value(), after);
}

TEST_F(OverflowTest, AWrongLengthIsDamage)
{
    Result<PageId> first = WriteOverflow(*pager_, test::RandomBytes(rng_, 1000));
    ASSERT_TRUE(first.IsOk());
    EXPECT_EQ(ReadOverflow(*pager_, *first, 999).GetStatus().Message(),
              "the database file is damaged: an overflow page has a wrong length");
    EXPECT_EQ(ReadOverflow(*pager_, *first, 1001).GetStatus().Message(),
              "the database file is damaged: an overflow chain ends too early");
    EXPECT_EQ(RewriteOverflow(*pager_, *first, test::RandomBytes(rng_, 5)).Code(),
              ErrorCode::kCorruption);
}

TEST_F(OverflowTest, AChainMustBeMadeOfOverflowPages)
{
    Result<WriteGuard> other = pager_->Allocate(PageType::kSlotted);
    ASSERT_TRUE(other.IsOk());
    const PageId id = other->Id();
    other->Release();
    EXPECT_EQ(ReadOverflow(*pager_, id, 10).GetStatus().Code(), ErrorCode::kCorruption);
    EXPECT_EQ(FreeOverflow(*pager_, id).Code(), ErrorCode::kCorruption);
}

TEST_F(OverflowTest, IfAllocationFailsHalfwayThePartialChainIsFreed)
{
    // With three of the four cache frames pinned, the chain can't get a second page.
    std::vector<WriteGuard> pinned;
    for (int i = 0; i < 3; ++i)
    {
        pinned.push_back(pager_->Allocate(PageType::kSlotted).Value());
    }
    const Result<PageId> first = WriteOverflow(*pager_, test::RandomBytes(rng_, 1000));
    EXPECT_EQ(first.GetStatus().Code(), ErrorCode::kResourceExhausted);
    EXPECT_EQ(pager_->FreePageCount(), 1u);
}

} // namespace
} // namespace mapsql
