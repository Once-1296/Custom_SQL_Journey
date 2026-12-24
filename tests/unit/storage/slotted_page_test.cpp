#include "storage/slotted_page.h"

#include "support/bytes.h"
#include "support/random.h"

#include <gtest/gtest.h>

#include <map>
#include <random>
#include <vector>

namespace mapsql
{
namespace
{

using test::Bytes;
using test::Text;

class SlottedPageTest : public testing::Test
{
protected:
    explicit SlottedPageTest(std::size_t size = 512) : buffer_(size), page_(buffer_)
    {
        page_.Init();
    }

    std::string CellText(std::uint16_t slot)
    {
        const Result<std::span<const std::byte>> cell = page_.Get(slot);
        return cell.IsOk() ? std::string(Text(*cell)) : "<" + cell.GetStatus().ToString() + ">";
    }

    std::vector<std::byte> buffer_;
    SlottedPage page_;
};

TEST_F(SlottedPageTest, ANewPageIsEmpty)
{
    EXPECT_EQ(page_.SlotCount(), 0);
    EXPECT_FALSE(page_.NextPage().IsValid());
    EXPECT_EQ(page_.FreeSpace(), 512u - 32u);
    EXPECT_TRUE(page_.Validate().IsOk());
}

TEST_F(SlottedPageTest, CellsAreStoredAndReadBack)
{
    EXPECT_EQ(page_.Insert(Bytes("first")), 0);
    EXPECT_EQ(page_.Insert(Bytes("second")), 1);
    EXPECT_EQ(CellText(0), "first");
    EXPECT_EQ(CellText(1), "second");
    EXPECT_EQ(page_.LiveCount(), 2u);
    EXPECT_EQ(page_.FreeSpace(), 512u - 32u - 2 * 4 - 11);
    EXPECT_TRUE(page_.Validate().IsOk());
}

TEST_F(SlottedPageTest, ADeletedCellsSlotIsEmptyAndReused)
{
    page_.Insert(Bytes("a"));
    page_.Insert(Bytes("b"));
    page_.Insert(Bytes("c"));
    ASSERT_TRUE(page_.Delete(1).IsOk());
    EXPECT_FALSE(page_.IsLive(1));
    EXPECT_EQ(page_.Get(1).GetStatus().Code(), ErrorCode::kNotFound);
    EXPECT_EQ(page_.Delete(1).Code(), ErrorCode::kNotFound);
    EXPECT_EQ(page_.Insert(Bytes("d")), 1);
    EXPECT_EQ(CellText(1), "d");
    EXPECT_TRUE(page_.Validate().IsOk());
}

TEST_F(SlottedPageTest, EmptySlotsAtTheEndAreDropped)
{
    page_.Insert(Bytes("a"));
    page_.Insert(Bytes("b"));
    page_.Insert(Bytes("c"));
    ASSERT_TRUE(page_.Delete(1).IsOk());
    ASSERT_TRUE(page_.Delete(2).IsOk());
    EXPECT_EQ(page_.SlotCount(), 1);
}

TEST_F(SlottedPageTest, ACellThatDoesntFitLeavesThePageAsItWas)
{
    const std::vector<std::byte> big(SlottedPageView::MaxCellSize(512), std::byte{7});
    EXPECT_EQ(page_.Insert(big), 0);
    EXPECT_EQ(page_.FreeSpace(), 0u);
    const std::vector<std::byte> before = buffer_;
    EXPECT_FALSE(page_.Insert(Bytes("x")));
    EXPECT_EQ(buffer_, before);
}

TEST_F(SlottedPageTest, DeletedSpaceIsReclaimedByCompaction)
{
    std::vector<std::uint16_t> slots;
    while (const auto slot = page_.Insert(Bytes("0123456789")))
    {
        slots.push_back(*slot);
    }
    for (std::size_t i = 0; i < slots.size(); i += 2)
    {
        ASSERT_TRUE(page_.Delete(slots[i]).IsOk());
    }
    // No hole is 30 bytes long, but together they are.
    const auto slot = page_.Insert(Bytes(std::string(30, 'z')));
    ASSERT_TRUE(slot);
    EXPECT_EQ(CellText(*slot), std::string(30, 'z'));
    for (std::size_t i = 1; i < slots.size(); i += 2)
    {
        EXPECT_EQ(CellText(slots[i]), "0123456789");
    }
    EXPECT_TRUE(page_.Validate().IsOk());
}

TEST_F(SlottedPageTest, UpdatesShrinkInPlaceAndGrowByMoving)
{
    page_.Insert(Bytes("hello"));
    page_.Insert(Bytes("world"));
    EXPECT_TRUE(page_.Update(0, Bytes("hi")).Value());
    EXPECT_EQ(CellText(0), "hi");
    EXPECT_TRUE(page_.Update(0, Bytes("a much longer cell")).Value());
    EXPECT_EQ(CellText(0), "a much longer cell");
    EXPECT_EQ(CellText(1), "world");
    EXPECT_TRUE(page_.Validate().IsOk());
}

TEST_F(SlottedPageTest, AnUpdateThatDoesntFitLeavesThePageAsItWas)
{
    page_.Insert(Bytes("small"));
    page_.Insert(Bytes(std::string(page_.FreeSpace() - 4, 'f')));
    const std::vector<std::byte> before = buffer_;
    EXPECT_FALSE(page_.Update(0, Bytes("bigger than before")).Value());
    EXPECT_EQ(buffer_, before);
}

TEST_F(SlottedPageTest, NextPageIsStored)
{
    page_.SetNextPage(PageId(42));
    EXPECT_EQ(page_.NextPage(), PageId(42));
}

TEST_F(SlottedPageTest, ValidateCatchesOverlappingCells)
{
    page_.Insert(Bytes("abcd"));
    page_.Insert(Bytes("efgh"));
    // Point slot 1 into the middle of slot 0's cell.
    StoreLe(buffer_.data() + 32 + 4,
            static_cast<std::uint16_t>(LoadLe<std::uint16_t>(buffer_.data() + 32) + 2));
    EXPECT_EQ(page_.Validate().Code(), ErrorCode::kCorruption);
}

TEST_F(SlottedPageTest, ASlotPointingOutsideThePageIsDamage)
{
    page_.Insert(Bytes("abcd"));
    StoreLe(buffer_.data() + 32 + 2, std::uint16_t{600}); // length past the page's end
    EXPECT_EQ(page_.Get(0).GetStatus().Code(), ErrorCode::kCorruption);
    EXPECT_EQ(page_.Validate().Code(), ErrorCode::kCorruption);
}

// A random workload checked against a map from slot to cell, on pages of every size class.
class SlottedPageModelTest : public testing::TestWithParam<std::uint32_t>
{
};

TEST_P(SlottedPageModelTest, RandomOperationsMatchAModel)
{
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    std::mt19937_64 rng(seed);
    const std::uint32_t size = GetParam();
    std::vector<std::byte> buffer(size);
    SlottedPage page(buffer);
    page.Init();
    std::map<std::uint16_t, std::vector<std::byte>> model;
    const std::size_t max_cell = SlottedPageView::MaxCellSize(size);
    const auto pick = [&](std::size_t n)
    { return std::uniform_int_distribution<std::size_t>(0, n - 1)(rng); };
    const auto random_cell = [&]
    {
        const std::size_t length =
            pick(10) == 0 ? 1 + pick(max_cell) : 1 + pick(std::max<std::size_t>(max_cell / 16, 1));
        return test::RandomBytes(rng, length);
    };
    for (std::uint64_t step = 0; step < 20000 * test::TestScale(); ++step)
    {
        const std::size_t choice = pick(10);
        if (model.empty() || choice < 4)
        {
            const std::vector<std::byte> cell = random_cell();
            const bool fits = page.CanInsert(cell.size());
            const auto slot = page.Insert(cell);
            ASSERT_EQ(slot.has_value(), fits);
            if (slot)
            {
                ASSERT_FALSE(model.contains(*slot));
                model[*slot] = cell;
            }
        }
        else
        {
            auto it = model.begin();
            std::advance(it, static_cast<std::ptrdiff_t>(pick(model.size())));
            if (choice < 7)
            {
                ASSERT_TRUE(page.Delete(it->first).IsOk());
                model.erase(it);
            }
            else if (choice < 9)
            {
                const std::vector<std::byte> cell = random_cell();
                const Result<bool> updated = page.Update(it->first, cell);
                ASSERT_TRUE(updated.IsOk());
                if (*updated)
                {
                    it->second = cell;
                }
            }
            else
            {
                page.Compact();
            }
        }
        ASSERT_TRUE(page.Validate().IsOk()) << "step " << step;
        std::size_t used = 0;
        for (const auto &[slot, cell] : model)
        {
            const Result<std::span<const std::byte>> stored = page.Get(slot);
            ASSERT_TRUE(stored.IsOk());
            ASSERT_TRUE(std::ranges::equal(*stored, cell)) << "slot " << slot;
            used += cell.size();
        }
        ASSERT_EQ(page.LiveCount(), model.size());
        ASSERT_EQ(page.FreeSpace(), size - 32 - 4 * std::size_t{page.SlotCount()} - used);
    }
}

INSTANTIATE_TEST_SUITE_P(PageSizes, SlottedPageModelTest, testing::Values(512u, 4096u, 65536u));

} // namespace
} // namespace mapsql
