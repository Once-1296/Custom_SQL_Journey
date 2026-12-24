#pragma once

// 64-bit integer arithmetic that reports overflow instead of overflowing, which C++ leaves
// undefined. Each function stores the exact result and returns true, or returns false (leaving
// `result` alone) when the result doesn't fit in an std::int64_t.
//
// The checks are written out rather than using compiler builtins, so every platform runs the code
// the tests run.

#include <cstdint>
#include <limits>

namespace mapsql
{

inline bool CheckedAdd(std::int64_t a, std::int64_t b, std::int64_t &result) noexcept
{
    constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
    constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();
    if ((b > 0 && a > kMax - b) || (b < 0 && a < kMin - b))
    {
        return false;
    }
    result = a + b;
    return true;
}

inline bool CheckedSubtract(std::int64_t a, std::int64_t b, std::int64_t &result) noexcept
{
    constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
    constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();
    if ((b < 0 && a > kMax + b) || (b > 0 && a < kMin + b))
    {
        return false;
    }
    result = a - b;
    return true;
}

inline bool CheckedMultiply(std::int64_t a, std::int64_t b, std::int64_t &result) noexcept
{
    constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
    constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();
    // Each test divides the limit the product must stay within by one factor; none of these
    // divisions can overflow (kMin is only ever divided by a positive number).
    if (a > 0)
    {
        if (b > 0 ? a > kMax / b : b < kMin / a)
        {
            return false;
        }
    }
    else if (a < 0)
    {
        if (b > 0 ? a < kMin / b : (b < 0 && a < kMax / b))
        {
            return false;
        }
    }
    result = a * b;
    return true;
}

inline bool CheckedNegate(std::int64_t a, std::int64_t &result) noexcept
{
    if (a == std::numeric_limits<std::int64_t>::min())
    {
        return false;
    }
    result = -a;
    return true;
}

} // namespace mapsql
