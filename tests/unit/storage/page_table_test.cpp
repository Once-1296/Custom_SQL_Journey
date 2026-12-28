#include "storage/page_table.h"

#include "support/random.h"

#include <gtest/gtest.h>

#include <random>
#include <unordered_map>

namespace mapsql
{
namespace
{

TEST(PageTableTest, FindsWhatWasInsertedAndForgetsWhatWasErased)
{
    PageTable table(4);
    EXPECT_TRUE(table.Empty());
    EXPECT_FALSE(table.Find(PageId(7)).IsValid());
    table.Insert(PageId(7), FrameId(0));
    table.Insert(PageId(9), FrameId(3));
    EXPECT_EQ(table.Find(PageId(7)), FrameId(0));
    EXPECT_EQ(table.Find(PageId(9)), FrameId(3));
    EXPECT_EQ(table.Size(), 2u);
    table.Erase(PageId(7));
    EXPECT_FALSE(table.Contains(PageId(7)));
    EXPECT_EQ(table.Find(PageId(9)), FrameId(3));
    table.Erase(PageId(7)); // not there: nothing happens
    EXPECT_EQ(table.Size(), 1u);
    // Page 0 marks empty slots, and is never there.
    EXPECT_FALSE(table.Contains(PageId(0)));
    table.Erase(PageId(0));
    EXPECT_EQ(table.Size(), 1u);
}

// Erasing moves later entries of a probe run back into the gap. Random inserts and erases on a
// small table, where runs are long and wrap around its end, must keep every page findable,
// checked against std::unordered_map.
TEST(PageTableTest, StaysCorrectUnderRandomInsertsAndErases)
{
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    std::mt19937_64 rng(seed);
    for (const std::size_t frames :
         {std::size_t{1}, std::size_t{7}, std::size_t{8}, std::size_t{100}})
    {
        PageTable table(frames);
        std::unordered_map<std::uint32_t, std::uint32_t> model;
        const std::uint32_t pages = static_cast<std::uint32_t>(frames * 3 + 5);
        for (int step = 0; step < 20000; ++step)
        {
            const std::uint32_t page = 1 + static_cast<std::uint32_t>(rng() % pages);
            const bool cached = model.contains(page);
            if (!cached && model.size() < frames && rng() % 2 == 0)
            {
                const std::uint32_t frame = static_cast<std::uint32_t>(rng() % frames);
                table.Insert(PageId(page), FrameId(frame));
                model[page] = frame;
            }
            else if (cached && rng() % 3 == 0)
            {
                table.Erase(PageId(page));
                model.erase(page);
            }
            ASSERT_EQ(table.Size(), model.size());
            for (std::uint32_t p = 1; p <= pages; ++p)
            {
                const auto it = model.find(p);
                ASSERT_EQ(table.Find(PageId(p)),
                          it == model.end() ? FrameId() : FrameId(it->second))
                    << "frames " << frames << ", step " << step << ", page " << p;
            }
        }
    }
}

} // namespace
} // namespace mapsql
