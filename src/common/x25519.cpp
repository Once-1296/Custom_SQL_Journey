#include "common/x25519.h"

#include "common/crypto.h"

#include <cstddef>

namespace mapsql
{
namespace
{

// A number modulo p = 2^255 - 19 as sixteen 16-bit limbs, least significant first. Each limb is
// an int64, so sums and products can grow past 16 bits before Carry brings them back.
using FieldElement = std::array<std::int64_t, 16>;

// Brings every limb back to 16 bits, moving the excess into the next limb. The top limb's excess
// wraps around to the bottom times 38, since 2^256 = 2 × 19 modulo p. The +2^16 and -1 keep each
// shift's result the floor of the division for negative limbs too.
void Carry(FieldElement &o) noexcept
{
    for (std::size_t i = 0; i < 16; ++i)
    {
        o[i] += std::int64_t{1} << 16;
        const std::int64_t carry = o[i] >> 16;
        if (i < 15)
        {
            o[i + 1] += carry - 1;
        }
        else
        {
            o[0] += 38 * (carry - 1);
        }
        o[i] -= carry * 65536;
    }
}

// Swaps p and q when `bit` is 1 and leaves them when it is 0, doing the same work either way.
void ConditionalSwap(FieldElement &p, FieldElement &q, std::int64_t bit) noexcept
{
    const std::int64_t mask = ~(bit - 1);
    for (std::size_t i = 0; i < 16; ++i)
    {
        const std::int64_t t = mask & (p[i] ^ q[i]);
        p[i] ^= t;
        q[i] ^= t;
    }
}

FieldElement Unpack(const X25519Key &bytes) noexcept
{
    FieldElement o{};
    for (std::size_t i = 0; i < 16; ++i)
    {
        o[i] = std::int64_t{bytes[2 * i]} + (std::int64_t{bytes[2 * i + 1]} << 8);
    }
    o[15] &= 0x7fff; // RFC 7748: the top bit of a u-coordinate is ignored
    return o;
}

// The number's 32 bytes, fully reduced: subtracting p twice when that doesn't go below zero.
X25519Key Pack(const FieldElement &n) noexcept
{
    FieldElement t = n;
    Carry(t);
    Carry(t);
    Carry(t);
    for (int round = 0; round < 2; ++round)
    {
        FieldElement m{};
        m[0] = t[0] - 0xffed;
        for (std::size_t i = 1; i < 15; ++i)
        {
            m[i] = t[i] - 0xffff - ((m[i - 1] >> 16) & 1);
            m[i - 1] &= 0xffff;
        }
        m[15] = t[15] - 0x7fff - ((m[14] >> 16) & 1);
        const std::int64_t borrow = (m[15] >> 16) & 1;
        m[14] &= 0xffff;
        ConditionalSwap(t, m, 1 - borrow);
    }
    X25519Key out{};
    for (std::size_t i = 0; i < 16; ++i)
    {
        out[2 * i] = static_cast<std::uint8_t>(t[i] & 0xff);
        out[2 * i + 1] = static_cast<std::uint8_t>((t[i] >> 8) & 0xff);
    }
    return out;
}

FieldElement Add(const FieldElement &a, const FieldElement &b) noexcept
{
    FieldElement o{};
    for (std::size_t i = 0; i < 16; ++i)
    {
        o[i] = a[i] + b[i];
    }
    return o;
}

FieldElement Subtract(const FieldElement &a, const FieldElement &b) noexcept
{
    FieldElement o{};
    for (std::size_t i = 0; i < 16; ++i)
    {
        o[i] = a[i] - b[i];
    }
    return o;
}

FieldElement Multiply(const FieldElement &a, const FieldElement &b) noexcept
{
    std::array<std::int64_t, 31> t{};
    for (std::size_t i = 0; i < 16; ++i)
    {
        for (std::size_t j = 0; j < 16; ++j)
        {
            t[i + j] += a[i] * b[j];
        }
    }
    for (std::size_t i = 0; i < 15; ++i)
    {
        t[i] += 38 * t[i + 16];
    }
    FieldElement o{};
    for (std::size_t i = 0; i < 16; ++i)
    {
        o[i] = t[i];
    }
    Carry(o);
    Carry(o);
    return o;
}

// 1 / a, as a^(p - 2) (Fermat): square-and-multiply over the bits of p - 2, which are all 1
// except bits 2 and 4.
FieldElement Invert(const FieldElement &a) noexcept
{
    FieldElement c = a;
    for (int bit = 253; bit >= 0; --bit)
    {
        c = Multiply(c, c);
        if (bit != 2 && bit != 4)
        {
            c = Multiply(c, a);
        }
    }
    return c;
}

} // namespace

X25519Key X25519(const X25519Key &scalar, const X25519Key &point) noexcept
{
    X25519Key k = scalar;
    k[0] &= 248;
    k[31] = static_cast<std::uint8_t>((k[31] & 127) | 64);
    const FieldElement x1 = Unpack(point);
    // The ladder keeps (x2 : z2) and (x3 : z3), two points one step apart, as RFC 7748 section 5
    // writes it; a, c are x2, z2 and b, d are x3, z3.
    FieldElement a{};
    FieldElement b = x1;
    FieldElement c{};
    FieldElement d{};
    a[0] = 1;
    d[0] = 1;
    const FieldElement a24 = {0xdb41, 1}; // 121665, (486662 - 2) / 4
    for (int i = 254; i >= 0; --i)
    {
        const std::int64_t bit = (k[static_cast<std::size_t>(i >> 3)] >> (i & 7)) & 1;
        ConditionalSwap(a, b, bit);
        ConditionalSwap(c, d, bit);
        FieldElement e = Add(a, c);
        a = Subtract(a, c);
        c = Add(b, d);
        b = Subtract(b, d);
        d = Multiply(e, e);
        const FieldElement f = Multiply(a, a);
        a = Multiply(c, a);
        c = Multiply(b, e);
        e = Add(a, c);
        a = Subtract(a, c);
        b = Multiply(a, a);
        c = Subtract(d, f);
        a = Multiply(c, a24);
        a = Add(a, d);
        c = Multiply(c, a);
        a = Multiply(d, f);
        d = Multiply(b, x1);
        b = Multiply(e, e);
        ConditionalSwap(a, b, bit);
        ConditionalSwap(c, d, bit);
    }
    return Pack(Multiply(a, Invert(c)));
}

X25519Key X25519PublicKey(const X25519Key &private_key) noexcept
{
    X25519Key base{};
    base[0] = 9;
    return X25519(private_key, base);
}

Result<X25519KeyPair> MakeX25519KeyPair()
{
    X25519Key private_key{};
    MAPSQL_RETURN_IF_ERROR(RandomBytes(private_key));
    return X25519KeyPair::FromPrivate(private_key);
}

} // namespace mapsql
