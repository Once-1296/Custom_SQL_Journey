#pragma once

#include <compare>
#include <cstdint>

namespace mapsql
{

// A 128-bit unsigned integer, for the few places 64 bits aren't enough: DECIMAL products and
// comparisons of DECIMALs with different scales. It is written out because MSVC has no __int128.
struct UInt128
{
    std::uint64_t high = 0;
    std::uint64_t low = 0;

    // a × b, exactly.
    static constexpr UInt128 Multiply(std::uint64_t a, std::uint64_t b) noexcept
    {
        const std::uint64_t a_low = a & 0xFFFF'FFFF;
        const std::uint64_t a_high = a >> 32;
        const std::uint64_t b_low = b & 0xFFFF'FFFF;
        const std::uint64_t b_high = b >> 32;
        const std::uint64_t low_low = a_low * b_low;
        const std::uint64_t low_high = a_low * b_high;
        const std::uint64_t high_low = a_high * b_low;
        const std::uint64_t middle =
            (low_low >> 32) + (low_high & 0xFFFF'FFFF) + (high_low & 0xFFFF'FFFF);
        return UInt128{a_high * b_high + (low_high >> 32) + (high_low >> 32) + (middle >> 32),
                       (middle << 32) | (low_low & 0xFFFF'FFFF)};
    }

    // This ÷ `divisor` (not 0), with the remainder stored in `remainder`.
    constexpr UInt128 Divide(std::uint64_t divisor, std::uint64_t &remainder) const noexcept
    {
        UInt128 quotient;
        std::uint64_t rest = 0;
        for (int bit = 127; bit >= 0; --bit)
        {
            const std::uint64_t next = bit >= 64 ? (high >> (bit - 64)) & 1 : (low >> bit) & 1;
            // rest × 2 + next may need 65 bits; then it is certainly at least the divisor, and
            // the wrapped subtraction below still gives the right (smaller) value.
            const bool carry = (rest >> 63) != 0;
            rest = (rest << 1) | next;
            if (carry || rest >= divisor)
            {
                rest -= divisor;
                if (bit >= 64)
                {
                    quotient.high |= std::uint64_t{1} << (bit - 64);
                }
                else
                {
                    quotient.low |= std::uint64_t{1} << bit;
                }
            }
        }
        remainder = rest;
        return quotient;
    }

    constexpr bool FitsIn64Bits() const noexcept { return high == 0; }

    // Members compare high first, which orders the numbers correctly.
    constexpr auto operator<=>(const UInt128 &) const noexcept = default;
};

} // namespace mapsql
