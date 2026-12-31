#include "index/btree.h"

#include "index/table_index.h"
#include "storage/file.h"
#include "support/random.h"

#include <gtest/gtest.h>

#include <map>
#include <random>
#include <string>

namespace mapsql
{
namespace
{

std::unique_ptr<Pager> SmallPager(std::uint32_t page_size = kMinPageSize)
{
    return Pager::Create(std::make_unique<MemoryFile>(), {.page_size = page_size}).Value();
}

std::string Key(int n)
{
    std::string key = std::to_string(n);
    return std::string(6 - std::min<std::size_t>(6, key.size()), '0') + key;
}

// Every entry, in order, as the tree's cursor reads them.
std::map<std::string, std::uint64_t> Contents(BTree &tree)
{
    std::map<std::string, std::uint64_t> contents;
    BTree::Cursor cursor = tree.First().Value();
    while (cursor.Valid())
    {
        contents.emplace(cursor.Key(), cursor.Value());
        EXPECT_TRUE(cursor.Next().IsOk());
    }
    return contents;
}

TEST(BTreeTest, AnEmptyTreeIsItsRootAlone)
{
    std::unique_ptr<Pager> pager = SmallPager();
    BTree tree = BTree::Create(*pager).Value();
    EXPECT_EQ(tree.Check().Value(), 0u);
    EXPECT_EQ(tree.Height().Value(), 1);
    EXPECT_FALSE(tree.First().Value().Valid());
    EXPECT_EQ(tree.Find("anything").Value(), std::nullopt);
    EXPECT_FALSE(tree.Erase("anything").Value());
}

TEST(BTreeTest, EntriesComeBackInKeyOrder)
{
    std::unique_ptr<Pager> pager = SmallPager();
    BTree tree = BTree::Create(*pager).Value();
    for (const int n : {5, 3, 9, 1, 7})
    {
        EXPECT_TRUE(tree.Insert(Key(n), static_cast<std::uint64_t>(n * 10)).Value());
    }
    const std::map<std::string, std::uint64_t> expected = {
        {Key(1), 10}, {Key(3), 30}, {Key(5), 50}, {Key(7), 70}, {Key(9), 90}};
    EXPECT_EQ(Contents(tree), expected);
    EXPECT_EQ(tree.Find(Key(7)).Value(), 70u);
}

TEST(BTreeTest, AKeyThatIsThereAlreadyChangesNothing)
{
    std::unique_ptr<Pager> pager = SmallPager();
    BTree tree = BTree::Create(*pager).Value();
    EXPECT_TRUE(tree.Insert("k", 1).Value());
    EXPECT_FALSE(tree.Insert("k", 2).Value());
    EXPECT_EQ(tree.Find("k").Value(), 1u);
}

// Keys compare as bytes, then by length: "a" before "a\0" before "ab", and 0xFF after 'z'.
TEST(BTreeTest, KeysCompareAsUnsignedBytes)
{
    std::unique_ptr<Pager> pager = SmallPager();
    BTree tree = BTree::Create(*pager).Value();
    const std::vector<std::string> keys = {
        std::string("\xff", 1), "ab", std::string("a\0", 2), "a", "", "z"};
    for (std::size_t i = 0; i < keys.size(); ++i)
    {
        ASSERT_TRUE(tree.Insert(keys[i], i).Value());
    }
    std::vector<std::string> order;
    for (const auto &[key, value] : Contents(tree))
    {
        order.push_back(key);
    }
    EXPECT_EQ(order, (std::vector<std::string>{"", "a", std::string("a\0", 2), "ab", "z",
                                               std::string("\xff", 1)}));
}

TEST(BTreeTest, SeekFindsTheFirstKeyAtOrAfter)
{
    std::unique_ptr<Pager> pager = SmallPager();
    BTree tree = BTree::Create(*pager).Value();
    for (int n = 0; n < 500; n += 2)
    {
        ASSERT_TRUE(tree.Insert(Key(n), static_cast<std::uint64_t>(n)).Value());
    }
    ASSERT_GT(tree.Height().Value(), 1); // the seeks cross leaves
    for (int n = 0; n < 500; ++n)
    {
        BTree::Cursor cursor = tree.Seek(Key(n)).Value();
        if (n >= 498)
        {
            EXPECT_EQ(cursor.Valid(), n == 498) << n;
            continue;
        }
        ASSERT_TRUE(cursor.Valid()) << n;
        EXPECT_EQ(cursor.Key(), Key(n % 2 == 0 ? n : n + 1)) << n;
    }
}

TEST(BTreeTest, AKeyLongerThanTheLimitIsRefused)
{
    std::unique_ptr<Pager> pager = SmallPager();
    BTree tree = BTree::Create(*pager).Value();
    const std::size_t limit = BTree::MaxKeySize(kMinPageSize);
    EXPECT_EQ(limit, 51u); // (512 - 24) / 8 - 10
    EXPECT_EQ(BTree::MaxKeySize(kDefaultPageSize), 499u);
    EXPECT_TRUE(tree.Insert(std::string(limit, 'k'), 1).Value());
    EXPECT_EQ(tree.Insert(std::string(limit + 1, 'k'), 1).GetStatus().Message(),
              "a B+tree key can be at most 51 bytes");
}

TEST(BTreeTest, GrowingAndShrinkingKeepsTheRootAndFreesEveryOtherPage)
{
    std::unique_ptr<Pager> pager = SmallPager();
    BTree tree = BTree::Create(*pager).Value();
    const PageId root = tree.Root();
    const std::uint32_t pages_before = pager->PageCount() - pager->FreePageCount();
    for (int n = 0; n < 3000; ++n)
    {
        ASSERT_TRUE(tree.Insert(Key(n), static_cast<std::uint64_t>(n)).Value());
    }
    EXPECT_GE(tree.Height().Value(), 3);
    EXPECT_EQ(tree.Check().Value(), 3000u);
    for (int n = 0; n < 3000; ++n)
    {
        ASSERT_TRUE(tree.Erase(Key(n)).Value()) << n;
    }
    EXPECT_EQ(tree.Root(), root);
    EXPECT_EQ(tree.Check().Value(), 0u);
    EXPECT_EQ(tree.Height().Value(), 1);
    EXPECT_EQ(pager->PageCount() - pager->FreePageCount(), pages_before);
}

TEST(BTreeTest, ClearEmptiesAndDropFreesEverything)
{
    std::unique_ptr<Pager> pager = SmallPager();
    const std::uint32_t used_before = pager->PageCount() - pager->FreePageCount();
    BTree tree = BTree::Create(*pager).Value();
    for (int n = 0; n < 1000; ++n)
    {
        ASSERT_TRUE(tree.Insert(Key(n), 1).Value());
    }
    ASSERT_TRUE(tree.Clear().IsOk());
    EXPECT_EQ(tree.Check().Value(), 0u);
    EXPECT_EQ(pager->PageCount() - pager->FreePageCount(), used_before + 1);
    ASSERT_TRUE(tree.Insert("again", 2).IsOk());
    ASSERT_TRUE(tree.Drop().IsOk());
    EXPECT_EQ(pager->PageCount() - pager->FreePageCount(), used_before);
}

// The model test: random inserts and erases, of keys of every length up to the limit, against a
// std::map, in the smallest pages so that splits, merges and rebalancing happen all the time. The
// whole structure is checked along the way.
class BTreeModelTest : public testing::TestWithParam<std::uint32_t>
{
};

TEST_P(BTreeModelTest, RandomOperationsMatchAMap)
{
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    std::mt19937_64 random(seed);
    const std::uint32_t page_size = GetParam();
    std::unique_ptr<Pager> pager = SmallPager(page_size);
    BTree tree = BTree::Create(*pager).Value();
    std::map<std::string, std::uint64_t> model;
    const std::size_t max_key = BTree::MaxKeySize(page_size);
    const auto random_key = [&]
    {
        // Mostly short keys from a small alphabet (so they collide), sometimes long ones.
        const std::size_t length = random() % 8 == 0 ? random() % (max_key + 1) : random() % 6;
        std::string key(length, 'a');
        for (char &c : key)
        {
            c = static_cast<char>("ab\0\xff"[random() % 4]);
        }
        return key;
    };
    const std::uint64_t operations = 20'000 * test::TestScale();
    for (std::uint64_t step = 0; step < operations; ++step)
    {
        // Grow for a while, then shrink, then grow again, so the tree's height goes up and down.
        const bool growing = (step / 4000) % 2 == 0;
        const std::string key = random_key();
        if (random() % 100 < (growing ? 70 : 30))
        {
            const std::uint64_t value = random();
            const bool added = model.emplace(key, value).second;
            const Result<bool> inserted = tree.Insert(key, value);
            ASSERT_TRUE(inserted.IsOk()) << step << ": " << inserted.GetStatus();
            ASSERT_EQ(*inserted, added) << step;
        }
        else if (!model.empty() && random() % 2 == 0)
        {
            // Erase a key that is there, so shrinking really shrinks.
            auto it = model.lower_bound(key);
            if (it == model.end())
            {
                it = model.begin();
            }
            const Result<bool> erased = tree.Erase(it->first);
            ASSERT_TRUE(erased.IsOk()) << step << ": " << erased.GetStatus();
            ASSERT_TRUE(*erased) << step;
            model.erase(it);
        }
        else
        {
            const Result<bool> erased = tree.Erase(key);
            ASSERT_TRUE(erased.IsOk()) << step << ": " << erased.GetStatus();
            ASSERT_EQ(*erased, model.erase(key) == 1) << step;
        }
        if (step % 997 == 0)
        {
            ASSERT_EQ(tree.Check().Value(), model.size()) << step;
            ASSERT_EQ(Contents(tree), model) << step;
            std::string probe = random_key();
            const auto expected = model.lower_bound(probe);
            BTree::Cursor cursor = tree.Seek(probe).Value();
            ASSERT_EQ(cursor.Valid(), expected != model.end()) << step;
            if (cursor.Valid())
            {
                EXPECT_EQ(cursor.Key(), expected->first) << step;
            }
            // A range read in place gives the model's values from probe up to another key.
            std::string end = random_key();
            if (end < probe)
            {
                std::swap(end, probe);
            }
            std::vector<std::uint64_t> in_range;
            for (auto it = model.lower_bound(probe); it != model.end() && it->first < end; ++it)
            {
                in_range.push_back(it->second);
            }
            std::vector<std::uint64_t> visited;
            ASSERT_TRUE(
                tree.VisitRange(probe, end, [&](std::uint64_t value) { visited.push_back(value); })
                    .IsOk());
            ASSERT_EQ(visited, in_range) << step;
        }
    }
    ASSERT_EQ(tree.Check().Value(), model.size());
    EXPECT_EQ(Contents(tree), model);
    for (const auto &[key, value] : model)
    {
        ASSERT_EQ(tree.Find(key).Value(), value);
    }
}

TEST(BTreeTest, KeysInOrderFillTheirPages)
{
    // A node that splits because a key goes past its end keeps three quarters of its entries,
    // so an in-order load takes about a third more leaves than its entries need, not twice as
    // many.
    std::unique_ptr<Pager> pager = SmallPager(512);
    BTree tree = BTree::Create(*pager).Value();
    const std::uint32_t before = pager->PageCount();
    constexpr int kKeys = 5000;
    for (int n = 0; n < kKeys; ++n)
    {
        ASSERT_TRUE(tree.Insert(Key(n), static_cast<std::uint64_t>(n)).Value());
    }
    ASSERT_EQ(tree.Check().Value(), static_cast<std::uint64_t>(kKeys));
    const std::size_t per_leaf = (512 - 24) / (2 + Key(0).size() + 8); // header, then entries
    const std::size_t leaves = (kKeys + per_leaf - 1) / per_leaf;
    const std::uint32_t used = pager->PageCount() - before - pager->FreePageCount();
    EXPECT_LE(used, leaves * 3 / 2) << used << " pages for " << leaves << " full leaves";
}

// Keys arriving mostly in order, as bulk loads and logs bring them, so most inserts take the
// path that appends to the last leaf; now and then a key elsewhere, an erase or a lookup past
// the end, which that path must notice.
TEST_P(BTreeModelTest, KeysInOrderMatchAMap)
{
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    std::mt19937_64 random(seed);
    const std::uint32_t page_size = GetParam();
    std::unique_ptr<Pager> pager = SmallPager(page_size);
    BTree tree = BTree::Create(*pager).Value();
    std::map<std::string, std::uint64_t> model;
    std::uint64_t next = 0;
    const auto key_of = [](std::uint64_t n)
    {
        std::string key(8, '\0');
        for (int i = 7; i >= 0; --i, n >>= 8)
        {
            key[static_cast<std::size_t>(i)] = static_cast<char>(n & 0xff);
        }
        return key + std::string(n % 3, 'x'); // a little longer now and then
    };
    for (std::uint64_t step = 0; step < 20'000 * test::TestScale(); ++step)
    {
        const std::uint64_t choice = random() % 100;
        if (choice < 80)
        {
            next += 1 + random() % 3;
            const std::string key = key_of(next);
            const std::uint64_t value = random();
            ASSERT_EQ(tree.Insert(key, value).Value(), model.emplace(key, value).second) << step;
        }
        else if (choice < 88 && next > 0)
        {
            const std::string key = key_of(random() % next); // somewhere before the end
            const std::uint64_t value = random();
            ASSERT_EQ(tree.Insert(key, value).Value(), model.emplace(key, value).second) << step;
        }
        else if (choice < 95 && !model.empty())
        {
            // Erase near the end now and then, so the last leaf changes under the fast path.
            auto it = random() % 2 == 0 ? std::prev(model.end())
                                        : model.lower_bound(key_of(random() % (next + 1)));
            if (it == model.end())
            {
                it = model.begin();
            }
            ASSERT_TRUE(tree.Erase(it->first).Value()) << step;
            model.erase(it);
        }
        else
        {
            // A range from past the end, or from somewhere inside.
            const std::string start = key_of(random() % 2 == 0 ? next + 1 : random() % (next + 1));
            std::vector<std::uint64_t> expected;
            for (auto it = model.lower_bound(start); it != model.end(); ++it)
            {
                expected.push_back(it->second);
            }
            std::vector<std::uint64_t> visited;
            ASSERT_TRUE(
                tree.VisitRange(start, std::nullopt, [&](std::uint64_t v) { visited.push_back(v); })
                    .IsOk());
            ASSERT_EQ(visited, expected) << step;
        }
        if (step % 997 == 0)
        {
            ASSERT_EQ(tree.Check().Value(), model.size()) << step;
            ASSERT_EQ(Contents(tree), model) << step;
        }
    }
    ASSERT_EQ(tree.Check().Value(), model.size());
    EXPECT_EQ(Contents(tree), model);
}

// A node whose keys all have one length says so in its header, and is then binary-searched (as an
// index of integers is). Keys of 9 bytes, like an encoded BIGINT; in the second half a key of
// another length arrives now and then, which must clear its node's hint (Check verifies every
// hint against the keys).
TEST_P(BTreeModelTest, FixedLengthKeysMatchAMap)
{
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    std::mt19937_64 random(seed);
    const std::uint32_t page_size = GetParam();
    std::unique_ptr<Pager> pager = SmallPager(page_size);
    BTree tree = BTree::Create(*pager).Value();
    std::map<std::string, std::uint64_t> model;
    const auto key_of = [](std::uint64_t n, std::size_t length)
    {
        std::string key(length, '\0');
        for (std::size_t i = length; i-- > 0; n >>= 8)
        {
            key[i] = static_cast<char>(n & 0xff);
        }
        return key;
    };
    const std::uint64_t operations = 20'000 * test::TestScale();
    for (std::uint64_t step = 0; step < operations; ++step)
    {
        const bool mixed = step > operations / 2 && random() % 50 == 0;
        const std::string key = key_of(random() % 5000, mixed ? 5 + random() % 8 : 9);
        const std::uint64_t choice = random() % 100;
        if (choice < 60)
        {
            const std::uint64_t value = random();
            ASSERT_EQ(tree.Insert(key, value).Value(), model.emplace(key, value).second) << step;
        }
        else if (choice < 85)
        {
            ASSERT_EQ(tree.Erase(key).Value(), model.erase(key) == 1) << step;
        }
        else
        {
            const auto found = model.find(key);
            ASSERT_EQ(tree.Find(key).Value(),
                      found == model.end() ? std::nullopt : std::optional(found->second))
                << step;
            const std::string end = key_of(random() % 5000, 9);
            std::vector<std::uint64_t> expected;
            for (auto it = model.lower_bound(key); it != model.end() && it->first < end; ++it)
            {
                expected.push_back(it->second);
            }
            std::vector<std::uint64_t> visited;
            ASSERT_TRUE(
                tree.VisitRange(key, end, [&](std::uint64_t v) { visited.push_back(v); }).IsOk());
            ASSERT_EQ(visited, expected) << step;
        }
        if (step % 997 == 0)
        {
            ASSERT_EQ(tree.Check().Value(), model.size()) << step;
            ASSERT_EQ(Contents(tree), model) << step;
        }
    }
    ASSERT_EQ(tree.Check().Value(), model.size());
    EXPECT_EQ(Contents(tree), model);
}

// MapSQL 2.x wrote 0 where the key-length hint goes: such a node is walked, as before.
TEST(BTreeTest, NodesWithoutTheHintAreStillSearched)
{
    std::unique_ptr<Pager> pager = SmallPager(512);
    BTree tree = BTree::Create(*pager).Value();
    for (int n = 0; n < 2000; ++n)
    {
        ASSERT_TRUE(tree.Insert(Key(n * 7 % 2000), static_cast<std::uint64_t>(n)).Value());
    }
    ASSERT_GE(tree.Height().Value(), 3);
    // Clear every node's hint, as a 2.x file has it.
    for (std::uint32_t page = 1; page < pager->PageCount(); ++page)
    {
        WriteGuard guard = pager->Write(PageId(page)).Value();
        const PageType type = GetPageType(guard.Data());
        if (type == PageType::kBTreeLeaf || type == PageType::kBTreeInternal)
        {
            guard.Data()[22] = std::byte{0};
            guard.Data()[23] = std::byte{0};
        }
    }
    for (int n = 0; n < 2000; ++n)
    {
        ASSERT_EQ(tree.Find(Key(n * 7 % 2000)).Value(), static_cast<std::uint64_t>(n)) << n;
    }
    std::vector<std::uint64_t> visited;
    ASSERT_TRUE(
        tree.VisitRange(Key(100), Key(110), [&](std::uint64_t v) { visited.push_back(v); }).IsOk());
    EXPECT_EQ(visited.size(), 10u);
    EXPECT_EQ(tree.Check().Value(), 2000u);
}

// An index's entry: its key, then its value (the row ID) in 8 big-endian bytes.
std::string KeyEndingWith(std::string_view key, std::uint64_t value)
{
    std::string entry(key);
    for (int shift = 56; shift >= 0; shift -= 8)
    {
        entry += static_cast<char>((value >> shift) & 0xff);
    }
    return entry;
}

// A tree whose keys hold their values (an index's) is the same map as any other tree.
TEST_P(BTreeModelTest, KeysThatHoldTheirValuesMatchAMap)
{
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    std::mt19937_64 random(seed);
    const std::uint32_t page_size = GetParam();
    std::unique_ptr<Pager> pager = SmallPager(page_size);
    BTree tree = BTree::Create(*pager, true).Value();
    std::map<std::string, std::uint64_t> model;
    const std::size_t max_prefix = BTree::MaxKeySize(page_size) - 8;
    const auto random_entry = [&]
    {
        // Short prefixes from a small alphabet and few values, so entries collide; sometimes a
        // long prefix.
        const std::size_t length = random() % 8 == 0 ? random() % (max_prefix + 1) : random() % 4;
        std::string prefix(length, 'a');
        for (char &c : prefix)
        {
            c = static_cast<char>("ab\0\xff"[random() % 4]);
        }
        const std::uint64_t value = random() % 64 == 0 ? random() : random() % 300;
        return std::pair(KeyEndingWith(prefix, value), value);
    };
    const std::uint64_t operations = 20'000 * test::TestScale();
    for (std::uint64_t step = 0; step < operations; ++step)
    {
        const bool growing = (step / 4000) % 2 == 0;
        const auto [key, value] = random_entry();
        if (random() % 100 < (growing ? 70 : 30))
        {
            const bool added = model.emplace(key, value).second;
            ASSERT_EQ(tree.Insert(key, value).Value(), added) << step;
        }
        else
        {
            auto it = model.lower_bound(key);
            const std::string erase = it != model.end() && random() % 2 == 0 ? it->first : key;
            ASSERT_EQ(tree.Erase(erase).Value(), model.erase(erase) == 1) << step;
        }
        if (step % 997 == 0)
        {
            ASSERT_EQ(tree.Check().Value(), model.size()) << step;
            ASSERT_EQ(Contents(tree), model) << step;
            const std::string probe = random_entry().first;
            std::vector<std::uint64_t> in_range;
            for (auto it = model.lower_bound(probe); it != model.end(); ++it)
            {
                in_range.push_back(it->second);
            }
            std::vector<std::uint64_t> visited;
            ASSERT_TRUE(
                tree.VisitRange(probe, std::nullopt, [&](std::uint64_t v) { visited.push_back(v); })
                    .IsOk());
            ASSERT_EQ(visited, in_range) << step;
        }
    }
    ASSERT_EQ(tree.Check().Value(), model.size());
    for (const auto &[key, value] : model)
    {
        ASSERT_EQ(tree.Find(key).Value(), value);
    }
}

// The same entries, with their values stored once instead of twice: about a third fewer pages
// for a BIGINT index (9-byte keys, 8-byte row IDs).
TEST(BTreeTest, KeysThatHoldTheirValuesTakeLessRoom)
{
    std::unique_ptr<Pager> plain_pager = SmallPager(4096);
    std::unique_ptr<Pager> keyed_pager = SmallPager(4096);
    BTree plain = BTree::Create(*plain_pager).Value();
    BTree keyed = BTree::Create(*keyed_pager, true).Value();
    for (std::uint64_t row = 1; row <= 50'000; ++row)
    {
        const std::string key = KeyEndingWith("k" + KeyEndingWith("", row * 7919 % 50'000), row);
        ASSERT_TRUE(plain.Insert(key, row).Value());
        ASSERT_TRUE(keyed.Insert(key, row).Value());
    }
    EXPECT_EQ(Contents(keyed), Contents(plain));
    EXPECT_LT(keyed_pager->PageCount() * 10, plain_pager->PageCount() * 8)
        << keyed_pager->PageCount() << " pages against " << plain_pager->PageCount();
}

// Each tree says in its pages how it keeps its values, so a tree opened by its root reads its
// entries right either way (a 2.x file's indexes store them after their keys).
TEST(BTreeTest, AnOpenedTreeKnowsHowItKeepsItsValues)
{
    std::unique_ptr<Pager> pager = SmallPager(512);
    PageId plain_root;
    PageId keyed_root;
    {
        BTree plain = BTree::Create(*pager).Value();
        BTree keyed = BTree::Create(*pager, true).Value();
        for (std::uint64_t row = 1; row <= 500; ++row)
        {
            ASSERT_TRUE(plain.Insert(KeyEndingWith("x", row), row + 1).Value());
            ASSERT_TRUE(keyed.Insert(KeyEndingWith("x", row), row).Value());
        }
        plain_root = plain.Root();
        keyed_root = keyed.Root();
    }
    BTree plain = BTree::Open(*pager, plain_root).Value();
    BTree keyed = BTree::Open(*pager, keyed_root).Value();
    EXPECT_EQ(plain.Check().Value(), 500u);
    EXPECT_EQ(keyed.Check().Value(), 500u);
    EXPECT_EQ(plain.Find(KeyEndingWith("x", 42)).Value(), 43u);
    EXPECT_EQ(keyed.Find(KeyEndingWith("x", 42)).Value(), 42u);
}

TEST(BTreeTest, AKeyMustEndWithItsValueWhereKeysHoldThem)
{
    std::unique_ptr<Pager> pager = SmallPager();
    BTree tree = BTree::Create(*pager, true).Value();
    const Status too_short = tree.Insert("short", 1).GetStatus();
    EXPECT_EQ(too_short.Code(), ErrorCode::kInternal);
    EXPECT_EQ(too_short.Message(), "a B+tree key doesn't end with its value");
    const Status other_value = tree.Insert(KeyEndingWith("k", 5), 6).GetStatus();
    EXPECT_EQ(other_value.Code(), ErrorCode::kInternal);
    EXPECT_EQ(other_value.Message(), "a B+tree key doesn't end with its value");
    EXPECT_TRUE(tree.Insert(KeyEndingWith("k", 5), 5).Value());
    EXPECT_EQ(tree.Check().Value(), 1u);
}

// A B+tree index's keys end with their rows' IDs, so it keeps each ID once: its pages say so in
// byte 13 (docs/internals/storage.md).
TEST(BTreeTest, AnIndexKeepsEachRowIdOnce)
{
    std::unique_ptr<Pager> pager = SmallPager(512);
    std::unique_ptr<TableIndex> index =
        TableIndex::Create(*pager, IndexSchema{.name = "by_n", .columns = {0}},
                           {LogicalType::BigInt()}, 1024)
            .Value();
    for (std::int64_t n = 1; n <= 300; ++n)
    {
        const Value row[] = {Value::BigInt(n * 7 % 300)};
        ASSERT_TRUE(index->Add(row, RowId(static_cast<std::uint64_t>(n))).IsOk());
    }
    BTree tree = BTree::Open(*pager, index->Root()).Value();
    ASSERT_GE(tree.Height().Value(), 2);
    EXPECT_EQ(tree.Check().Value(), 300u);
    for (std::uint32_t page = 1; page < pager->PageCount(); ++page)
    {
        const ReadGuard guard = pager->Read(PageId(page)).Value();
        const PageType type = GetPageType(guard.Data());
        if (type == PageType::kBTreeLeaf || type == PageType::kBTreeInternal)
        {
            EXPECT_EQ(guard.Data()[13], std::byte{1}) << "page " << page;
        }
    }
}

// A key in a leaf of such a tree that is too short to end with a value is damage.
TEST(BTreeTest, AKeyTooShortToHoldItsValueIsDamage)
{
    std::unique_ptr<Pager> pager = SmallPager();
    BTree tree = BTree::Create(*pager, true).Value();
    ASSERT_TRUE(tree.Insert(KeyEndingWith("k", 5), 5).Value());
    {
        // The root leaf's only entry, at byte 24: its key's length, 9, made 4.
        WriteGuard guard = pager->Write(tree.Root()).Value();
        guard.Data()[24] = std::byte{4};
        guard.Data()[22] = std::byte{0};
    }
    const Status status = tree.Check().GetStatus();
    EXPECT_EQ(status.Code(), ErrorCode::kCorruption);
    EXPECT_EQ(status.Message(),
              "the database file is damaged: a B+tree leaf's key is too short to hold its value");
    // Lookups and range reads find it too, rather than read a value from before the key.
    EXPECT_EQ(tree.Find(KeyEndingWith("k", 5)).GetStatus().Message(), status.Message());
    EXPECT_EQ(tree.VisitRange("", std::nullopt, [](std::uint64_t) {}).Message(), status.Message());
}

// A node that keeps its values differently from its root is damage, found by Check and by reads.
TEST(BTreeTest, ANodeThatDisagreesWithItsRootIsDamaged)
{
    std::unique_ptr<Pager> pager = SmallPager(512);
    BTree tree = BTree::Create(*pager, true).Value();
    for (std::uint64_t row = 1; row <= 300; ++row)
    {
        ASSERT_TRUE(tree.Insert(KeyEndingWith("x", row), row).Value());
    }
    ASSERT_GE(tree.Height().Value(), 2);
    std::uint32_t damaged = 0;
    for (std::uint32_t page = 1; page < pager->PageCount() && damaged == 0; ++page)
    {
        WriteGuard guard = pager->Write(PageId(page)).Value();
        if (PageId(page) != tree.Root() && GetPageType(guard.Data()) == PageType::kBTreeLeaf)
        {
            guard.Data()[13] = std::byte{0};
            damaged = page;
        }
    }
    ASSERT_NE(damaged, 0u);
    const Status status = tree.Check().GetStatus();
    EXPECT_EQ(status.Code(), ErrorCode::kCorruption);
    EXPECT_EQ(status.Message(), "the database file is damaged: a B+tree page " +
                                    std::to_string(damaged) +
                                    " doesn't keep its values as its root does");
}

// Ranges read backwards (a scan in descending order) and ranges cut short, against the map:
// fixed-length keys, which binary search, and keys of any length, which nodes walk, both while
// erases leave separators that no key equals any more.
TEST_P(BTreeModelTest, RangesBackwardsAndCutShortMatchAMap)
{
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    std::mt19937_64 random(seed);
    for (const bool fixed : {true, false})
    {
        std::unique_ptr<Pager> pager = SmallPager(GetParam());
        BTree tree = BTree::Create(*pager).Value();
        std::map<std::string, std::uint64_t> model;
        const auto random_key = [&]
        {
            if (fixed)
            {
                return Key(static_cast<int>(random() % 5000));
            }
            std::string key(1 + random() % 12, 'a');
            for (char &c : key)
            {
                c = static_cast<char>("abc\0\xff"[random() % 5]);
            }
            return key;
        };
        const std::uint64_t operations = 12'000 * test::TestScale();
        for (std::uint64_t step = 0; step < operations; ++step)
        {
            const std::string key = random_key();
            if (random() % 100 < ((step / 3000) % 2 == 0 ? 75 : 35))
            {
                const std::uint64_t value = random() % 100000;
                ASSERT_EQ(tree.Insert(key, value).Value(), model.emplace(key, value).second);
            }
            else
            {
                ASSERT_EQ(tree.Erase(key).Value(), model.erase(key) == 1);
            }
            if (step % 211 != 0)
            {
                continue;
            }
            std::string start = random_key();
            std::optional<std::string> stop;
            if (random() % 4 != 0)
            {
                stop = random_key();
                if (*stop < start)
                {
                    std::swap(*stop, start);
                }
            }
            const std::size_t cut = random() % 3 == 0 ? model.size() + 1 : 1 + random() % 40;
            std::vector<std::uint64_t> forward;
            for (auto it = model.lower_bound(start);
                 it != model.end() && (!stop || it->first < *stop); ++it)
            {
                forward.push_back(it->second);
            }
            std::vector<std::uint64_t> backward(forward.rbegin(), forward.rend());
            forward.resize(std::min(forward.size(), cut));
            backward.resize(std::min(backward.size(), cut));
            const auto collect = [&](std::vector<std::uint64_t> &into)
            {
                return [&into, cut](std::string_view, std::uint64_t value)
                {
                    into.push_back(value);
                    return into.size() < cut;
                };
            };
            const std::optional<std::string_view> until =
                stop ? std::optional<std::string_view>(*stop) : std::nullopt;
            std::vector<std::uint64_t> visited;
            ASSERT_TRUE(tree.VisitRangeUntil(start, until, collect(visited)).IsOk());
            ASSERT_EQ(visited, forward) << step;
            visited.clear();
            ASSERT_TRUE(tree.VisitRangeBackward(start, until, collect(visited)).IsOk());
            ASSERT_EQ(visited, backward) << step << (fixed ? " fixed" : " any length");
        }
    }
}

INSTANTIATE_TEST_SUITE_P(PageSizes, BTreeModelTest, testing::Values(512u, 1024u, 4096u),
                         [](const testing::TestParamInfo<std::uint32_t> &size)
                         { return std::to_string(size.param); });

} // namespace
} // namespace mapsql
