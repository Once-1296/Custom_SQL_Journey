#include "index/hash_index.h"

#include "storage/file.h"
#include "support/random.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <random>
#include <set>
#include <string>

namespace mapsql
{
namespace
{

std::unique_ptr<Pager> SmallPager(std::uint32_t page_size = kMinPageSize)
{
    return Pager::Create(std::make_unique<MemoryFile>(), {.page_size = page_size}).Value();
}

std::vector<std::uint64_t> Sorted(std::vector<std::uint64_t> values)
{
    std::sort(values.begin(), values.end());
    return values;
}

TEST(HashIndexTest, AKeyFindsEveryValueStoredWithIt)
{
    std::unique_ptr<Pager> pager = SmallPager();
    HashIndex index = HashIndex::Create(*pager).Value();
    EXPECT_TRUE(index.Insert("ada", 1).Value());
    EXPECT_TRUE(index.Insert("ada", 2).Value());
    EXPECT_TRUE(index.Insert("bob", 3).Value());
    EXPECT_FALSE(index.Insert("ada", 2).Value()); // the same pair again
    EXPECT_EQ(Sorted(index.Find("ada").Value()), (std::vector<std::uint64_t>{1, 2}));
    EXPECT_EQ(index.Find("bob").Value(), (std::vector<std::uint64_t>{3}));
    EXPECT_TRUE(index.Find("carol").Value().empty());
    EXPECT_EQ(index.Size(), 3u);
}

TEST(HashIndexTest, ErasingRemovesOnePair)
{
    std::unique_ptr<Pager> pager = SmallPager();
    HashIndex index = HashIndex::Create(*pager).Value();
    ASSERT_TRUE(index.Insert("k", 1).IsOk());
    ASSERT_TRUE(index.Insert("k", 2).IsOk());
    EXPECT_TRUE(index.Erase("k", 1).Value());
    EXPECT_FALSE(index.Erase("k", 1).Value());
    EXPECT_FALSE(index.Erase("other", 2).Value());
    EXPECT_EQ(index.Find("k").Value(), (std::vector<std::uint64_t>{2}));
}

TEST(HashIndexTest, ItGrowsABucketAtATimeAndSurvivesReopening)
{
    std::unique_ptr<Pager> pager = SmallPager();
    HashIndex index = HashIndex::Create(*pager).Value();
    for (std::uint64_t n = 0; n < 2000; ++n)
    {
        ASSERT_TRUE(index.Insert("key" + std::to_string(n % 700), n).Value());
    }
    const std::uint32_t buckets = index.Check().Value();
    EXPECT_GT(buckets, 50u);
    HashIndex reopened = HashIndex::Open(*pager, index.Root()).Value();
    EXPECT_EQ(reopened.Check().Value(), buckets);
    EXPECT_EQ(reopened.Size(), 2000u);
    EXPECT_EQ(Sorted(reopened.Find("key5").Value()), (std::vector<std::uint64_t>{5, 705, 1405}));
}

TEST(HashIndexTest, ClearEmptiesAndDropFreesEverything)
{
    std::unique_ptr<Pager> pager = SmallPager();
    const std::uint32_t used_before = pager->PageCount() - pager->FreePageCount();
    HashIndex index = HashIndex::Create(*pager).Value();
    for (std::uint64_t n = 0; n < 1500; ++n)
    {
        ASSERT_TRUE(index.Insert(std::to_string(n), n).IsOk());
    }
    ASSERT_TRUE(index.Clear().IsOk());
    EXPECT_EQ(index.Check().Value(), 1u);
    EXPECT_EQ(index.Size(), 0u);
    EXPECT_EQ(pager->PageCount() - pager->FreePageCount(), used_before + 2); // root and a bucket
    ASSERT_TRUE(index.Drop().IsOk());
    EXPECT_EQ(pager->PageCount() - pager->FreePageCount(), used_before);
}

TEST(HashIndexTest, AKeyLongerThanTheLimitIsRefused)
{
    std::unique_ptr<Pager> pager = SmallPager();
    HashIndex index = HashIndex::Create(*pager).Value();
    EXPECT_EQ(HashIndex::MaxKeySize(kMinPageSize), 43u); // (512 - 24) / 8 - 18
    EXPECT_TRUE(index.Insert(std::string(43, 'k'), 1).Value());
    EXPECT_EQ(index.Insert(std::string(44, 'k'), 1).GetStatus().Message(),
              "a hash index key can be at most 43 bytes");
}

// Random inserts and erases against a set of pairs, in small pages so buckets overflow and split
// all the time; the structure is checked along the way, and once more after reopening.
class HashIndexModelTest : public testing::TestWithParam<std::uint32_t>
{
};

TEST_P(HashIndexModelTest, RandomOperationsMatchASetOfPairs)
{
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    std::mt19937_64 random(seed);
    std::unique_ptr<Pager> pager = SmallPager(GetParam());
    HashIndex index = HashIndex::Create(*pager).Value();
    std::set<std::pair<std::string, std::uint64_t>> model;
    const std::size_t max_key = HashIndex::MaxKeySize(GetParam());
    const auto random_key = [&]
    {
        const std::size_t length = random() % 10 == 0 ? random() % (max_key + 1) : random() % 4;
        std::string key(length, 'a');
        for (char &c : key)
        {
            c = "ab\0\xff"[random() % 4];
        }
        return key;
    };
    const std::uint64_t operations = 15'000 * test::TestScale();
    for (std::uint64_t step = 0; step < operations; ++step)
    {
        const std::string key = random_key();
        const std::uint64_t value = random() % 8;
        if (random() % 3 != 0)
        {
            const Result<bool> inserted = index.Insert(key, value);
            ASSERT_TRUE(inserted.IsOk()) << step << ": " << inserted.GetStatus();
            ASSERT_EQ(*inserted, model.emplace(key, value).second) << step;
        }
        else
        {
            const Result<bool> erased = index.Erase(key, value);
            ASSERT_TRUE(erased.IsOk()) << step << ": " << erased.GetStatus();
            ASSERT_EQ(*erased, model.erase({key, value}) == 1) << step;
        }
        if (step % 991 == 0)
        {
            const Result<std::uint32_t> checked = index.Check();
            ASSERT_TRUE(checked.IsOk()) << step << ": " << checked.GetStatus();
            const std::string probe = random_key();
            std::vector<std::uint64_t> expected;
            for (auto it = model.lower_bound({probe, 0}); it != model.end() && it->first == probe;
                 ++it)
            {
                expected.push_back(it->second);
            }
            ASSERT_EQ(Sorted(index.Find(probe).Value()), expected) << step;
        }
    }
    EXPECT_EQ(index.Size(), model.size());
    HashIndex reopened = HashIndex::Open(*pager, index.Root()).Value();
    ASSERT_TRUE(reopened.Check().IsOk());
    for (const auto &[key, value] : model)
    {
        const std::vector<std::uint64_t> found = reopened.Find(key).Value();
        ASSERT_NE(std::find(found.begin(), found.end(), value), found.end());
    }
}

INSTANTIATE_TEST_SUITE_P(PageSizes, HashIndexModelTest, testing::Values(512u, 4096u),
                         [](const testing::TestParamInfo<std::uint32_t> &size)
                         { return std::to_string(size.param); });

} // namespace
} // namespace mapsql
