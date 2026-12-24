#include "common/strong_id.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <sstream>
#include <type_traits>
#include <unordered_set>

namespace mapsql
{
namespace
{

struct PageIdTag
{
};
struct FrameIdTag
{
};
struct RowIdTag
{
};
using PageId = StrongId<PageIdTag>;
using FrameId = StrongId<FrameIdTag>;
using RowId = StrongId<RowIdTag, std::uint64_t>;

TEST(StrongIdTest, DefaultConstructedIdIsInvalid)
{
    const PageId id;
    EXPECT_FALSE(id.IsValid());
    EXPECT_EQ(id, PageId::Invalid());
    EXPECT_EQ(id.Value(), PageId::kInvalidValue);
}

TEST(StrongIdTest, AnExplicitValueIsValidAndRoundTrips)
{
    const PageId id(42);
    EXPECT_TRUE(id.IsValid());
    EXPECT_EQ(id.Value(), 42u);
}

TEST(StrongIdTest, ZeroIsAValidId)
{
    EXPECT_TRUE(PageId(0).IsValid());
}

TEST(StrongIdTest, IdsCompareByValue)
{
    EXPECT_EQ(PageId(3), PageId(3));
    EXPECT_NE(PageId(3), PageId(4));
    EXPECT_LT(PageId(3), PageId(4));
    EXPECT_GT(PageId(5), PageId(4));
}

TEST(StrongIdTest, DifferentTagsAreIncompatibleTypes)
{
    // Compile-time guarantees, written as a test so they are documented and checked.
    static_assert(!std::is_convertible_v<PageId, FrameId>);
    static_assert(!std::is_convertible_v<FrameId, PageId>);
    static_assert(!std::is_convertible_v<std::uint32_t, PageId>, "construction is explicit");
    static_assert(!std::is_convertible_v<PageId, std::uint32_t>, "use Value() to get the number");
}

TEST(StrongIdTest, HasNoSpaceOverhead)
{
    static_assert(sizeof(PageId) == sizeof(std::uint32_t));
    static_assert(sizeof(RowId) == sizeof(std::uint64_t));
    static_assert(std::is_trivially_copyable_v<PageId>, "IDs are copied into pages with memcpy");
}

TEST(StrongIdTest, WorksAsAHashKey)
{
    const std::unordered_set<PageId> ids{PageId(1), PageId(2), PageId(1)};
    EXPECT_EQ(ids.size(), 2u);
    EXPECT_TRUE(ids.contains(PageId(2)));
    EXPECT_FALSE(ids.contains(PageId(3)));
}

TEST(StrongIdTest, WorksInConstantExpressions)
{
    constexpr PageId id(7);
    static_assert(id.Value() == 7);
    static_assert(id.IsValid());
    static_assert(!PageId::Invalid().IsValid());
}

TEST(StrongIdTest, AWiderRepresentationReservesItsOwnMaximum)
{
    EXPECT_EQ(RowId::kInvalidValue, std::numeric_limits<std::uint64_t>::max());
    EXPECT_TRUE(RowId(std::uint64_t{1} << 40).IsValid());
    EXPECT_FALSE(RowId().IsValid());
}

TEST(StrongIdTest, PrintsItsValueOrInvalid)
{
    std::ostringstream out;
    out << PageId(12) << ' ' << PageId() << ' ' << StrongId<PageIdTag, std::uint8_t>(65);
    EXPECT_EQ(out.str(), "12 invalid 65");
}

} // namespace
} // namespace mapsql
