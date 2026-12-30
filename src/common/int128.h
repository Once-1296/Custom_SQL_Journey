#pragma once

#include "common/uint128.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace mapsql
{

// A signed 128-bit integer, for DECIMALs of more than 18 digits (types/number.h): the sums of
// DECIMAL columns and arithmetic on them. Two's complement in two 64-bit words, written out
// because MSVC has no __int128. Every operation that can overflow says whether it did.
class Int128
{
public:
    constexpr Int128() noexcept = default;
    constexpr Int128(std::int64_t value) noexcept // NOLINT: widening is always exact
        : high_(value < 0 ? ~std::uint64_t{0} : 0), low_(static_cast<std::uint64_t>(value))
    {
    }
    static constexpr Int128 FromWords(std::uint64_t high, std::uint64_t low) noexcept
    {
        Int128 x;
        x.high_ = high;
        x.low_ = low;
        return x;
    }

    constexpr bool IsNegative() const noexcept { return (high_ >> 63) != 0; }
    constexpr bool IsZero() const noexcept { return high_ == 0 && low_ == 0; }
    constexpr std::uint64_t High() const noexcept { return high_; }
    constexpr std::uint64_t Low() const noexcept { return low_; }

    // Whether the value is an int64_t, and that value.
    constexpr bool FitsIn64Bits() const noexcept
    {
        return high_ == (static_cast<std::int64_t>(low_) < 0 ? ~std::uint64_t{0} : 0);
    }
    constexpr std::int64_t ToInt64() const noexcept { return static_cast<std::int64_t>(low_); }

    // The absolute value as unsigned (exact, also for the most negative value).
    constexpr UInt128 Magnitude() const noexcept
    {
        if (!IsNegative())
        {
            return UInt128{high_, low_};
        }
        const Int128 negated = Wrapped(~high_, ~low_, 1);
        return UInt128{negated.high_, negated.low_};
    }
    // `magnitude` with a sign; false if it doesn't fit.
    static constexpr bool FromMagnitude(UInt128 magnitude, bool negative, Int128 &out) noexcept
    {
        const std::uint64_t top = std::uint64_t{1} << 63;
        if (magnitude.high > top || (magnitude.high == top && (magnitude.low != 0 || !negative)))
        {
            return false;
        }
        out = FromWords(magnitude.high, magnitude.low);
        if (negative)
        {
            out = Wrapped(~out.high_, ~out.low_, 1);
        }
        return true;
    }

    static constexpr bool Add(Int128 a, Int128 b, Int128 &out) noexcept
    {
        const std::uint64_t low = a.low_ + b.low_;
        out = FromWords(a.high_ + b.high_ + (low < a.low_ ? 1 : 0), low);
        // Overflow: both operands have one sign and the result the other.
        return !(a.IsNegative() == b.IsNegative() && out.IsNegative() != a.IsNegative());
    }
    static constexpr bool Subtract(Int128 a, Int128 b, Int128 &out) noexcept
    {
        const std::uint64_t low = a.low_ - b.low_;
        out = FromWords(a.high_ - b.high_ - (a.low_ < b.low_ ? 1 : 0), low);
        return !(a.IsNegative() != b.IsNegative() && out.IsNegative() != a.IsNegative());
    }
    static constexpr bool Multiply(Int128 a, Int128 b, Int128 &out) noexcept
    {
        UInt128 product;
        if (!MultiplyMagnitudes(a.Magnitude(), b.Magnitude(), product))
        {
            return false;
        }
        return FromMagnitude(product, a.IsNegative() != b.IsNegative(), out);
    }
    // a / b (b not 0), rounded half away from zero.
    static constexpr bool DivideRounded(Int128 a, Int128 b, Int128 &out) noexcept
    {
        UInt128 remainder;
        const UInt128 divisor = b.Magnitude();
        UInt128 quotient = DivideMagnitudes(a.Magnitude(), divisor, remainder);
        // Round up when the remainder is at least half the divisor: remainder >= divisor -
        // remainder, which can't overflow.
        if (!(remainder < Minus(divisor, remainder)))
        {
            quotient = Minus(quotient, UInt128{~std::uint64_t{0}, ~std::uint64_t{0}}); // + 1
        }
        return FromMagnitude(quotient, a.IsNegative() != b.IsNegative(), out);
    }

    // 10^n for 0 <= n <= 38.
    static constexpr Int128 PowerOfTen(int n) noexcept
    {
        Int128 x = 1;
        for (int i = 0; i < n; ++i)
        {
            Multiply(x, 10, x);
        }
        return x;
    }
    // Whether |x| < 10^digits, for 1 <= digits <= 38.
    bool HasAtMostDigits(int digits) const noexcept;

    // The number with `scale` digits after the point: "-12.30" for -1230 at scale 2.
    std::string ToString(int scale) const;
    double ToDouble(int scale) const noexcept;

    // Sixteen bytes whose order, compared byte by byte, is the numbers' order: the big-endian
    // words with the sign bit flipped. A Vector keeps a wide DECIMAL's values so.
    std::string Encode() const;
    static Int128 Decode(std::string_view bytes) noexcept;

    friend constexpr bool operator==(Int128 a, Int128 b) noexcept
    {
        return a.high_ == b.high_ && a.low_ == b.low_;
    }
    friend constexpr bool operator<(Int128 a, Int128 b) noexcept
    {
        const auto ah = static_cast<std::int64_t>(a.high_);
        const auto bh = static_cast<std::int64_t>(b.high_);
        return ah != bh ? ah < bh : a.low_ < b.low_;
    }

private:
    // (high, low) + add, wrapping.
    static constexpr Int128 Wrapped(std::uint64_t high, std::uint64_t low, std::uint64_t add)
    {
        const std::uint64_t sum = low + add;
        return FromWords(high + (sum < low ? 1 : 0), sum);
    }
    static constexpr UInt128 Minus(UInt128 a, UInt128 b) noexcept
    {
        return UInt128{a.high - b.high - (a.low < b.low ? 1 : 0), a.low - b.low};
    }
    static constexpr bool MultiplyMagnitudes(UInt128 a, UInt128 b, UInt128 &out) noexcept
    {
        if (a.high != 0 && b.high != 0)
        {
            return false;
        }
        const UInt128 low = UInt128::Multiply(a.low, b.low);
        const UInt128 cross =
            UInt128::Multiply(a.high != 0 ? a.high : b.high, a.high != 0 ? b.low : a.low);
        if (cross.high != 0)
        {
            return false;
        }
        const std::uint64_t high = low.high + cross.low;
        if (high < low.high)
        {
            return false;
        }
        out = UInt128{high, low.low};
        return true;
    }
    // Long division, a bit at a time: a / b (b not 0) and its remainder.
    static constexpr UInt128 DivideMagnitudes(UInt128 a, UInt128 b, UInt128 &remainder) noexcept
    {
        UInt128 quotient;
        UInt128 rest;
        for (int bit = 127; bit >= 0; --bit)
        {
            rest = UInt128{(rest.high << 1) | (rest.low >> 63), rest.low << 1};
            const std::uint64_t next = bit >= 64 ? (a.high >> (bit - 64)) & 1 : (a.low >> bit) & 1;
            rest.low |= next;
            if (!(rest < b))
            {
                rest = Minus(rest, b);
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

    std::uint64_t high_ = 0;
    std::uint64_t low_ = 0;
};

} // namespace mapsql
