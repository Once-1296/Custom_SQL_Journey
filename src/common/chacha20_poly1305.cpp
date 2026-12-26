#include "common/chacha20_poly1305.h"

#include "common/crypto.h"

#include <algorithm>
#include <bit>
#include <cstring>

namespace mapsql
{
namespace
{

std::uint32_t ChaChaLoad32(const std::uint8_t *in) noexcept
{
    return std::uint32_t{in[0]} | (std::uint32_t{in[1]} << 8) | (std::uint32_t{in[2]} << 16) |
           (std::uint32_t{in[3]} << 24);
}

void ChaChaStore32(std::uint8_t *out, std::uint32_t value) noexcept
{
    for (int i = 0; i < 4; ++i)
    {
        out[i] = static_cast<std::uint8_t>(value >> (8 * i));
    }
}

void QuarterRound(std::array<std::uint32_t, 16> &x, std::size_t a, std::size_t b, std::size_t c,
                  std::size_t d) noexcept
{
    x[a] += x[b];
    x[d] = std::rotl(x[d] ^ x[a], 16);
    x[c] += x[d];
    x[b] = std::rotl(x[b] ^ x[c], 12);
    x[a] += x[b];
    x[d] = std::rotl(x[d] ^ x[a], 8);
    x[c] += x[d];
    x[b] = std::rotl(x[b] ^ x[c], 7);
}

// Poly1305's input for the AEAD (RFC 8439 section 2.8): each part padded with zeros to 16 bytes.
void PadTo16(Poly1305 &mac, std::size_t size) noexcept
{
    static constexpr std::array<std::uint8_t, 16> kZeros{};
    if (size % 16 != 0)
    {
        mac.Update(std::span(kZeros.data(), 16 - size % 16));
    }
}

Poly1305Tag AeadTag(const ChaChaKey &key, const ChaChaNonce &nonce,
                    std::span<const std::uint8_t> associated_data,
                    std::span<const std::uint8_t> ciphertext) noexcept
{
    const std::array<std::uint8_t, 64> first = ChaCha20Block(key, 0, nonce);
    Poly1305 mac(std::span<const std::uint8_t, 32>(first.data(), 32));
    mac.Update(associated_data);
    PadTo16(mac, associated_data.size());
    mac.Update(ciphertext);
    PadTo16(mac, ciphertext.size());
    std::array<std::uint8_t, 16> lengths{};
    for (int i = 0; i < 8; ++i)
    {
        lengths[static_cast<std::size_t>(i)] =
            static_cast<std::uint8_t>(std::uint64_t{associated_data.size()} >> (8 * i));
        lengths[static_cast<std::size_t>(8 + i)] =
            static_cast<std::uint8_t>(std::uint64_t{ciphertext.size()} >> (8 * i));
    }
    mac.Update(lengths);
    return mac.Finish();
}

} // namespace

std::array<std::uint8_t, 64> ChaCha20Block(const ChaChaKey &key, std::uint32_t counter,
                                           const ChaChaNonce &nonce) noexcept
{
    // "expand 32-byte k", the key, the block counter and the nonce.
    std::array<std::uint32_t, 16> state = {0x61707865, 0x3320646e, 0x79622d32, 0x6b206574};
    for (std::size_t i = 0; i < 8; ++i)
    {
        state[4 + i] = ChaChaLoad32(key.data() + 4 * i);
    }
    state[12] = counter;
    for (std::size_t i = 0; i < 3; ++i)
    {
        state[13 + i] = ChaChaLoad32(nonce.data() + 4 * i);
    }
    std::array<std::uint32_t, 16> x = state;
    for (int round = 0; round < 10; ++round)
    {
        QuarterRound(x, 0, 4, 8, 12); // the columns
        QuarterRound(x, 1, 5, 9, 13);
        QuarterRound(x, 2, 6, 10, 14);
        QuarterRound(x, 3, 7, 11, 15);
        QuarterRound(x, 0, 5, 10, 15); // the diagonals
        QuarterRound(x, 1, 6, 11, 12);
        QuarterRound(x, 2, 7, 8, 13);
        QuarterRound(x, 3, 4, 9, 14);
    }
    std::array<std::uint8_t, 64> out{};
    for (std::size_t i = 0; i < 16; ++i)
    {
        ChaChaStore32(out.data() + 4 * i, x[i] + state[i]);
    }
    return out;
}

void ChaCha20Xor(const ChaChaKey &key, std::uint32_t counter, const ChaChaNonce &nonce,
                 std::span<std::uint8_t> bytes) noexcept
{
    for (std::size_t at = 0; at < bytes.size(); at += 64, ++counter)
    {
        const std::array<std::uint8_t, 64> stream = ChaCha20Block(key, counter, nonce);
        const std::size_t count = std::min<std::size_t>(64, bytes.size() - at);
        for (std::size_t i = 0; i < count; ++i)
        {
            bytes[at + i] ^= stream[i];
        }
    }
}

// Poly1305 in 26-bit limbs (after poly1305-donna), so every product fits in 64 bits: the
// accumulator h becomes (h + block) × r modulo 2^130 - 5 for each 16-byte block.
Poly1305::Poly1305(std::span<const std::uint8_t, 32> key) noexcept
{
    // r, clamped as the RFC says (some bits of it must be zero).
    r_[0] = ChaChaLoad32(key.data()) & 0x3ffffff;
    r_[1] = (ChaChaLoad32(key.data() + 3) >> 2) & 0x3ffff03;
    r_[2] = (ChaChaLoad32(key.data() + 6) >> 4) & 0x3ffc0ff;
    r_[3] = (ChaChaLoad32(key.data() + 9) >> 6) & 0x3f03fff;
    r_[4] = (ChaChaLoad32(key.data() + 12) >> 8) & 0x00fffff;
    for (std::size_t i = 0; i < 4; ++i)
    {
        pad_[i] = ChaChaLoad32(key.data() + 16 + 4 * i);
    }
}

void Poly1305::Block(const std::uint8_t *block, std::uint32_t high_bit) noexcept
{
    const std::uint64_t r0 = r_[0], r1 = r_[1], r2 = r_[2], r3 = r_[3], r4 = r_[4];
    const std::uint64_t s1 = r1 * 5, s2 = r2 * 5, s3 = r3 * 5, s4 = r4 * 5;
    std::uint64_t h0 = h_[0] + (ChaChaLoad32(block) & 0x3ffffff);
    std::uint64_t h1 = h_[1] + ((ChaChaLoad32(block + 3) >> 2) & 0x3ffffff);
    std::uint64_t h2 = h_[2] + ((ChaChaLoad32(block + 6) >> 4) & 0x3ffffff);
    std::uint64_t h3 = h_[3] + ((ChaChaLoad32(block + 9) >> 6) & 0x3ffffff);
    std::uint64_t h4 = h_[4] + ((ChaChaLoad32(block + 12) >> 8) | high_bit);
    // h × r: limbs past the fifth wrap around times 5, since 2^130 = 5 modulo 2^130 - 5.
    const std::uint64_t d0 = h0 * r0 + h1 * s4 + h2 * s3 + h3 * s2 + h4 * s1;
    std::uint64_t d1 = h0 * r1 + h1 * r0 + h2 * s4 + h3 * s3 + h4 * s2;
    std::uint64_t d2 = h0 * r2 + h1 * r1 + h2 * r0 + h3 * s4 + h4 * s3;
    std::uint64_t d3 = h0 * r3 + h1 * r2 + h2 * r1 + h3 * r0 + h4 * s4;
    std::uint64_t d4 = h0 * r4 + h1 * r3 + h2 * r2 + h3 * r1 + h4 * r0;
    std::uint64_t carry = d0 >> 26;
    h0 = d0 & 0x3ffffff;
    d1 += carry;
    carry = d1 >> 26;
    h1 = d1 & 0x3ffffff;
    d2 += carry;
    carry = d2 >> 26;
    h2 = d2 & 0x3ffffff;
    d3 += carry;
    carry = d3 >> 26;
    h3 = d3 & 0x3ffffff;
    d4 += carry;
    carry = d4 >> 26;
    h4 = d4 & 0x3ffffff;
    h0 += carry * 5;
    carry = h0 >> 26;
    h0 &= 0x3ffffff;
    h1 += carry;
    h_ = {static_cast<std::uint32_t>(h0), static_cast<std::uint32_t>(h1),
          static_cast<std::uint32_t>(h2), static_cast<std::uint32_t>(h3),
          static_cast<std::uint32_t>(h4)};
}

void Poly1305::Update(std::span<const std::uint8_t> bytes) noexcept
{
    if (bytes.empty())
    {
        return; // its data() may be null, which memcpy mustn't get even for no bytes
    }
    std::size_t at = 0;
    if (buffered_ > 0)
    {
        const std::size_t take = std::min(bytes.size(), 16 - buffered_);
        std::memcpy(buffer_.data() + buffered_, bytes.data(), take);
        buffered_ += take;
        at = take;
        if (buffered_ < 16)
        {
            return;
        }
        Block(buffer_.data(), 1u << 24);
        buffered_ = 0;
    }
    for (; at + 16 <= bytes.size(); at += 16)
    {
        Block(bytes.data() + at, 1u << 24);
    }
    if (at < bytes.size())
    {
        std::memcpy(buffer_.data(), bytes.data() + at, bytes.size() - at);
        buffered_ = bytes.size() - at;
    }
}

Poly1305Tag Poly1305::Finish() noexcept
{
    if (buffered_ > 0)
    {
        // A short last block gets a 1 byte after it instead of the 2^128 bit.
        buffer_[buffered_] = 1;
        std::fill(buffer_.begin() + static_cast<std::ptrdiff_t>(buffered_) + 1, buffer_.end(),
                  std::uint8_t{0});
        Block(buffer_.data(), 0);
        buffered_ = 0;
    }
    std::uint32_t h0 = h_[0], h1 = h_[1], h2 = h_[2], h3 = h_[3], h4 = h_[4];
    std::uint32_t carry = h1 >> 26;
    h1 &= 0x3ffffff;
    h2 += carry;
    carry = h2 >> 26;
    h2 &= 0x3ffffff;
    h3 += carry;
    carry = h3 >> 26;
    h3 &= 0x3ffffff;
    h4 += carry;
    carry = h4 >> 26;
    h4 &= 0x3ffffff;
    h0 += carry * 5;
    carry = h0 >> 26;
    h0 &= 0x3ffffff;
    h1 += carry;
    // g = h - p; take it instead of h when it doesn't go below zero, without branching.
    std::uint32_t g0 = h0 + 5;
    carry = g0 >> 26;
    g0 &= 0x3ffffff;
    std::uint32_t g1 = h1 + carry;
    carry = g1 >> 26;
    g1 &= 0x3ffffff;
    std::uint32_t g2 = h2 + carry;
    carry = g2 >> 26;
    g2 &= 0x3ffffff;
    std::uint32_t g3 = h3 + carry;
    carry = g3 >> 26;
    g3 &= 0x3ffffff;
    const std::uint32_t g4 = h4 + carry - (1u << 26);
    std::uint32_t mask = (g4 >> 31) - 1; // all ones when g didn't go below zero
    g0 &= mask;
    g1 &= mask;
    g2 &= mask;
    g3 &= mask;
    const std::uint32_t g4_masked = g4 & mask;
    mask = ~mask;
    h0 = (h0 & mask) | g0;
    h1 = (h1 & mask) | g1;
    h2 = (h2 & mask) | g2;
    h3 = (h3 & mask) | g3;
    h4 = (h4 & mask) | g4_masked;
    // h modulo 2^128, plus s.
    const std::uint32_t w0 = h0 | (h1 << 26);
    const std::uint32_t w1 = (h1 >> 6) | (h2 << 20);
    const std::uint32_t w2 = (h2 >> 12) | (h3 << 14);
    const std::uint32_t w3 = (h3 >> 18) | (h4 << 8);
    std::uint64_t sum = std::uint64_t{w0} + pad_[0];
    Poly1305Tag tag{};
    ChaChaStore32(tag.data(), static_cast<std::uint32_t>(sum));
    sum = std::uint64_t{w1} + pad_[1] + (sum >> 32);
    ChaChaStore32(tag.data() + 4, static_cast<std::uint32_t>(sum));
    sum = std::uint64_t{w2} + pad_[2] + (sum >> 32);
    ChaChaStore32(tag.data() + 8, static_cast<std::uint32_t>(sum));
    sum = std::uint64_t{w3} + pad_[3] + (sum >> 32);
    ChaChaStore32(tag.data() + 12, static_cast<std::uint32_t>(sum));
    return tag;
}

Poly1305Tag Poly1305::Of(std::span<const std::uint8_t, 32> key,
                         std::span<const std::uint8_t> message) noexcept
{
    Poly1305 mac(key);
    mac.Update(message);
    return mac.Finish();
}

void AeadSeal(const ChaChaKey &key, const ChaChaNonce &nonce,
              std::span<const std::uint8_t> associated_data,
              std::span<const std::uint8_t> plaintext, std::vector<std::uint8_t> &out)
{
    const std::size_t start = out.size();
    out.insert(out.end(), plaintext.begin(), plaintext.end());
    const std::span<std::uint8_t> ciphertext(out.data() + start, plaintext.size());
    ChaCha20Xor(key, 1, nonce, ciphertext);
    const Poly1305Tag tag = AeadTag(key, nonce, associated_data, ciphertext);
    out.insert(out.end(), tag.begin(), tag.end());
}

bool AeadOpen(const ChaChaKey &key, const ChaChaNonce &nonce,
              std::span<const std::uint8_t> associated_data, std::span<const std::uint8_t> sealed,
              std::vector<std::uint8_t> &out)
{
    if (sealed.size() < kAeadTagSize)
    {
        return false;
    }
    const std::span<const std::uint8_t> ciphertext = sealed.first(sealed.size() - kAeadTagSize);
    const Poly1305Tag expected = AeadTag(key, nonce, associated_data, ciphertext);
    if (!ConstantTimeEqual(expected, sealed.last(kAeadTagSize)))
    {
        return false;
    }
    const std::size_t start = out.size();
    out.insert(out.end(), ciphertext.begin(), ciphertext.end());
    ChaCha20Xor(key, 1, nonce, std::span(out.data() + start, ciphertext.size()));
    return true;
}

} // namespace mapsql
