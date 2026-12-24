#include "common/checked_math.h"

#include "support/random.h"

#include <gtest/gtest.h>

#include <limits>
#include <random>

namespace mapsql
{
namespace
{

constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();

TEST(CheckedMathTest, AddReportsOverflow)
{
    std::int64_t result = 0;
    EXPECT_TRUE(CheckedAdd(2, 3, result));
    EXPECT_EQ(result, 5);
    EXPECT_TRUE(CheckedAdd(kMin, kMax, result));
    EXPECT_EQ(result, -1);
    EXPECT_FALSE(CheckedAdd(kMax, 1, result));
    EXPECT_FALSE(CheckedAdd(kMin, -1, result));
    EXPECT_EQ(result, -1); // left alone on overflow
}

TEST(CheckedMathTest, SubtractReportsOverflow)
{
    std::int64_t result = 0;
    EXPECT_TRUE(CheckedSubtract(-1, kMin, result));
    EXPECT_EQ(result, kMax);
    EXPECT_FALSE(CheckedSubtract(0, kMin, result));
    EXPECT_FALSE(CheckedSubtract(kMin, 1, result));
    EXPECT_FALSE(CheckedSubtract(kMax, -1, result));
}

TEST(CheckedMathTest, MultiplyReportsOverflow)
{
    std::int64_t result = 0;
    EXPECT_TRUE(CheckedMultiply(3'037'000'499, 3'037'000'499, result));
    EXPECT_EQ(result, 9'223'372'030'926'249'001);
    EXPECT_FALSE(CheckedMultiply(3'037'000'500, 3'037'000'500, result));
    EXPECT_TRUE(CheckedMultiply(-(std::int64_t{1} << 32), std::int64_t{1} << 31, result));
    EXPECT_EQ(result, kMin);
    EXPECT_FALSE(CheckedMultiply(std::int64_t{1} << 32, std::int64_t{1} << 31, result));
    EXPECT_FALSE(CheckedMultiply(kMin, -1, result));
    EXPECT_FALSE(CheckedMultiply(-1, kMin, result));
    EXPECT_TRUE(CheckedMultiply(kMin, 1, result));
    EXPECT_EQ(result, kMin);
    EXPECT_TRUE(CheckedMultiply(0, kMin, result));
    EXPECT_EQ(result, 0);
}

TEST(CheckedMathTest, NegateReportsOverflow)
{
    std::int64_t result = 0;
    EXPECT_TRUE(CheckedNegate(kMax, result));
    EXPECT_EQ(result, -kMax);
    EXPECT_FALSE(CheckedNegate(kMin, result));
}

#if defined(__SIZEOF_INT128__)
__extension__ typedef __int128 Int128; // GCC and Clang only, so -Wpedantic needs telling

// Compares every operation with 128-bit arithmetic, which can't overflow here, on numbers near
// zero, near the limits and in between.
TEST(CheckedMathTest, AgreesWithWiderArithmetic)
{
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    std::mt19937_64 random(seed);
    const auto pick = [&]() -> std::int64_t
    {
        switch (random() % 4)
        {
        case 0:
            return static_cast<std::int64_t>(random() % 2001) - 1000;
        case 1:
            return kMax - static_cast<std::int64_t>(random() % 1000);
        case 2:
            return kMin + static_cast<std::int64_t>(random() % 1000);
        default:
            return static_cast<std::int64_t>(random() >> (random() % 64));
        }
    };
    const auto fits = [](Int128 value)
    { return value >= static_cast<Int128>(kMin) && value <= static_cast<Int128>(kMax); };
    for (std::uint64_t i = 0; i < 100'000 * test::TestScale(); ++i)
    {
        const std::int64_t a = (random() % 2 == 0) ? pick() : pick() / 2;
        const std::int64_t b = pick();
        const Int128 wide_a = a;
        const Int128 wide_b = b;
        std::int64_t result = 0;
        ASSERT_EQ(CheckedAdd(a, b, result), fits(wide_a + wide_b)) << a << " + " << b;
        ASSERT_EQ(CheckedSubtract(a, b, result), fits(wide_a - wide_b)) << a << " - " << b;
        ASSERT_EQ(CheckedMultiply(a, b, result), fits(wide_a * wide_b)) << a << " * " << b;
        if (fits(wide_a * wide_b))
        {
            ASSERT_EQ(result, static_cast<std::int64_t>(wide_a * wide_b)) << a << " * " << b;
        }
    }
}
#endif

} // namespace
} // namespace mapsql
