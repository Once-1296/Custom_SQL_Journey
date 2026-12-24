#include "common/arena.h"

#include "support/expect_assert.h"
#include "support/random.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mapsql
{
namespace
{

bool IsAligned(const void *pointer, std::size_t alignment)
{
    return reinterpret_cast<std::uintptr_t>(pointer) % alignment == 0;
}

// Arena::Create<T> is only available for types the arena can create.
template <typename T>
concept CanCreate = requires(Arena &arena) { arena.Create<T>(); };

TEST(ArenaTest, AllocationsHaveTheRequestedAlignment)
{
    constexpr std::size_t kAlignments[] = {1, 2, 4, 8, 16, 32, 64, 4096};
    Arena arena;
    for (const std::size_t alignment : kAlignments)
    {
        SCOPED_TRACE(testing::Message() << "alignment " << alignment);
        static_cast<void>(arena.Allocate(1, 1)); // knock the cursor off any natural alignment
        EXPECT_TRUE(IsAligned(arena.Allocate(24, alignment), alignment));
    }
}

TEST(ArenaTest, AllocationsNeverOverlap)
{
    // Fill many randomly sized allocations with their own byte pattern, then check that none was
    // overwritten. Small blocks make the test cross many block boundaries, and sizes above the
    // block size exercise the separate path for large requests.
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    std::mt19937_64 rng(seed);
    std::uniform_int_distribution<std::size_t> size_distribution(0, 2000);
    std::uniform_int_distribution<int> alignment_shift(0, 6);

    struct Chunk
    {
        unsigned char *data;
        std::size_t size;
        unsigned char fill;
    };
    Arena arena(1024);
    std::vector<Chunk> chunks;
    for (int i = 0; i < 5000; ++i)
    {
        const std::size_t size = size_distribution(rng);
        const std::size_t alignment = std::size_t{1} << alignment_shift(rng);
        auto *data = static_cast<unsigned char *>(arena.Allocate(size, alignment));
        ASSERT_TRUE(IsAligned(data, alignment));
        const auto fill = static_cast<unsigned char>(i % 251);
        std::memset(data, fill, size);
        chunks.push_back({data, size, fill});
    }
    for (std::size_t i = 0; i < chunks.size(); ++i)
    {
        const Chunk &chunk = chunks[i];
        const bool intact = std::all_of(chunk.data, chunk.data + chunk.size,
                                        [&](unsigned char byte) { return byte == chunk.fill; });
        ASSERT_TRUE(intact) << "allocation " << i << " was overwritten";
    }
}

TEST(ArenaTest, ZeroByteAllocationsGetDistinctAddresses)
{
    Arena arena;
    const void *first = arena.Allocate(0, 1);
    const void *second = arena.Allocate(0, 1);
    EXPECT_NE(first, nullptr);
    EXPECT_NE(first, second);
}

TEST(ArenaTest, LargeAllocationsWorkAlongsideSmallOnes)
{
    constexpr std::size_t kLarge = std::size_t{1} << 20; // far bigger than a block
    Arena arena(1024);
    auto *before = static_cast<unsigned char *>(arena.Allocate(16, 1));
    std::memset(before, 0xAA, 16);
    auto *large = static_cast<unsigned char *>(arena.Allocate(kLarge, 64));
    ASSERT_TRUE(IsAligned(large, 64));
    std::memset(large, 0x55, kLarge);
    auto *after = static_cast<unsigned char *>(arena.Allocate(16, 1));
    std::memset(after, 0xBB, 16);

    EXPECT_TRUE(std::all_of(before, before + 16, [](unsigned char b) { return b == 0xAA; }));
    EXPECT_TRUE(std::all_of(large, large + kLarge, [](unsigned char b) { return b == 0x55; }));
    EXPECT_TRUE(std::all_of(after, after + 16, [](unsigned char b) { return b == 0xBB; }));
}

struct Point
{
    Point(int x_value, int y_value) : x(x_value), y(y_value) {}
    int x;
    int y;
};

TEST(ArenaTest, CreateConstructsAnObjectInPlace)
{
    Arena arena;
    const Point *point = arena.Create<Point>(3, 4);
    EXPECT_EQ(point->x, 3);
    EXPECT_EQ(point->y, 4);
    EXPECT_TRUE(IsAligned(point, alignof(Point)));
}

TEST(ArenaTest, CreateOnlyAcceptsTriviallyDestructibleTypes)
{
    // The arena never runs destructors, so creating a std::string in it would leak.
    static_assert(CanCreate<int>);
    static_assert(CanCreate<Point>);
    static_assert(!CanCreate<std::string>);
}

TEST(ArenaTest, CopyStringMakesAnIndependentCopy)
{
    Arena arena;
    std::string source = "users";
    const std::string_view copy = arena.CopyString(source);
    source[0] = 'X';
    EXPECT_EQ(copy, "users");
}

TEST(ArenaTest, CopyStringKeepsEmbeddedNulsAndAddsATerminator)
{
    Arena arena;
    const std::string_view text("a\0b", 3);
    const std::string_view copy = arena.CopyString(text);
    EXPECT_EQ(copy, text);
    EXPECT_EQ(copy.data()[copy.size()], '\0');
}

TEST(ArenaTest, CopyStringOfEmptyTextIsAnEmptyCString)
{
    Arena arena;
    const std::string_view copy = arena.CopyString("");
    EXPECT_TRUE(copy.empty());
    ASSERT_NE(copy.data(), nullptr);
    EXPECT_EQ(copy.data()[0], '\0');
}

TEST(ArenaTest, BytesAllocatedCountsTheRequestedBytes)
{
    Arena arena;
    EXPECT_EQ(arena.BytesAllocated(), 0u);
    static_cast<void>(arena.Allocate(10, 1));
    static_cast<void>(arena.Allocate(20, 8));
    EXPECT_EQ(arena.BytesAllocated(), 30u);
}

TEST(ArenaTest, ResetFreesEverythingAndTheArenaStaysUsable)
{
    Arena arena;
    static_cast<void>(arena.Allocate(100, 1));
    arena.Reset();
    EXPECT_EQ(arena.BytesAllocated(), 0u);

    auto *memory = static_cast<unsigned char *>(arena.Allocate(100, 1));
    std::memset(memory, 1, 100); // AddressSanitizer would report reuse of freed memory
    EXPECT_EQ(arena.BytesAllocated(), 100u);
}

TEST(ArenaTest, MovingAnArenaKeepsItsMemoryValid)
{
    Arena source;
    const std::string_view text = source.CopyString("survives the move");
    const Arena destination(std::move(source));
    EXPECT_EQ(text, "survives the move"); // the blocks moved, not the bytes
    EXPECT_GT(destination.BytesAllocated(), 0u);
}

TEST(ArenaTest, AMovedFromArenaIsEmptyAndUsable)
{
    Arena source;
    static_cast<void>(source.CopyString("taken"));
    Arena destination(std::move(source));
    EXPECT_EQ(source.BytesAllocated(), 0u); // NOLINT(bugprone-use-after-move): documented state
    EXPECT_EQ(source.CopyString("fresh"), "fresh");
}

TEST(ArenaTest, MoveAssignmentFreesTheOldMemoryAndTakesTheNew)
{
    Arena target;
    static_cast<void>(target.Allocate(64, 1)); // LeakSanitizer would report this if never freed
    Arena source;
    const std::string_view text = source.CopyString("from source");
    target = std::move(source);
    EXPECT_EQ(text, "from source");
    EXPECT_EQ(target.BytesAllocated(), 12u); // "from source" plus its '\0'
}

TEST(ArenaDeathTest, AlignmentMustBeAPowerOfTwo)
{
    Arena arena;
    MAPSQL_EXPECT_ASSERT_FAILURE(static_cast<void>(arena.Allocate(8, 3)));
}

} // namespace
} // namespace mapsql
