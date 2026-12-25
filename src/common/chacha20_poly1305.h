#pragma once

// ChaCha20-Poly1305 (RFC 8439): authenticated encryption. ChaCha20 turns a 32-byte key and a
// 12-byte nonce into a stream of bytes to XOR with the message; Poly1305 computes a 16-byte tag
// over the encrypted message and the "associated data" (bytes that travel in the clear but must
// not change), so any change to either is detected. A key must never encrypt two messages with
// the same nonce; net/noise.h counts them.

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace mapsql
{

using ChaChaKey = std::array<std::uint8_t, 32>;
using ChaChaNonce = std::array<std::uint8_t, 12>;
using Poly1305Tag = std::array<std::uint8_t, 16>;
inline constexpr std::size_t kAeadTagSize = 16;

// One 64-byte block of ChaCha20's key stream (RFC 8439 section 2.3).
std::array<std::uint8_t, 64> ChaCha20Block(const ChaChaKey &key, std::uint32_t counter,
                                           const ChaChaNonce &nonce) noexcept;

// XORs `bytes` with the key stream starting at block `counter` (section 2.4), encrypting or
// decrypting them in place.
void ChaCha20Xor(const ChaChaKey &key, std::uint32_t counter, const ChaChaNonce &nonce,
                 std::span<std::uint8_t> bytes) noexcept;

// Poly1305 (section 2.5): a tag for a message under a one-time key, fed in pieces.
class Poly1305
{
public:
    explicit Poly1305(std::span<const std::uint8_t, 32> key) noexcept;
    void Update(std::span<const std::uint8_t> bytes) noexcept;
    Poly1305Tag Finish() noexcept;

    static Poly1305Tag Of(std::span<const std::uint8_t, 32> key,
                          std::span<const std::uint8_t> message) noexcept;

private:
    void Block(const std::uint8_t *block, std::uint32_t high_bit) noexcept;

    std::array<std::uint32_t, 5> r_{};   // the clamped key, in 26-bit limbs
    std::array<std::uint32_t, 5> h_{};   // the accumulator, in 26-bit limbs
    std::array<std::uint32_t, 4> pad_{}; // s, added at the end
    std::array<std::uint8_t, 16> buffer_{};
    std::size_t buffered_ = 0;
};

// Encrypts `plaintext` and appends the ciphertext, then the 16-byte tag, to `out` (section 2.8).
void AeadSeal(const ChaChaKey &key, const ChaChaNonce &nonce,
              std::span<const std::uint8_t> associated_data,
              std::span<const std::uint8_t> plaintext, std::vector<std::uint8_t> &out);

// Checks the tag at the end of `sealed` and appends the decrypted bytes to `out`. False, with
// `out` unchanged, if the tag doesn't match: the bytes or the associated data were changed (or
// the key or nonce is another one).
bool AeadOpen(const ChaChaKey &key, const ChaChaNonce &nonce,
              std::span<const std::uint8_t> associated_data, std::span<const std::uint8_t> sealed,
              std::vector<std::uint8_t> &out);

} // namespace mapsql
