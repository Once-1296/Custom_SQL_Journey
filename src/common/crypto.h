#pragma once

// The cryptography the server's login needs, written out because MapSQL has no dependencies:
// SHA-256 (FIPS 180-4), HMAC-SHA-256 (RFC 2104), PBKDF2-HMAC-SHA-256 (RFC 8018), random bytes
// from the operating system, and a comparison that takes the same time whatever the bytes.
// Together they make SCRAM-SHA-256 (RFC 5802, RFC 7677): the password never crosses the network
// and the server never stores it.

#include "common/status.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace mapsql
{

using Sha256Digest = std::array<std::uint8_t, 32>;

class Sha256
{
public:
    Sha256() noexcept;
    void Update(std::span<const std::uint8_t> bytes) noexcept;
    void Update(std::string_view text) noexcept;
    Sha256Digest Finish() noexcept;

    static Sha256Digest Of(std::span<const std::uint8_t> bytes) noexcept;
    static Sha256Digest Of(std::string_view text) noexcept;

private:
    void Compress(const std::uint8_t *block) noexcept;

    std::array<std::uint32_t, 8> state_;
    std::array<std::uint8_t, 64> buffer_{};
    std::size_t buffered_ = 0;
    std::uint64_t length_ = 0; // in bytes
};

Sha256Digest HmacSha256(std::span<const std::uint8_t> key,
                        std::span<const std::uint8_t> message) noexcept;

// `length` bytes derived from the password and salt with `iterations` rounds.
std::string Pbkdf2Sha256(std::string_view password, std::span<const std::uint8_t> salt,
                         std::uint32_t iterations, std::size_t length);

// Bytes from the operating system's secure random source. kIoError if it can't be read.
Status RandomBytes(std::span<std::uint8_t> out);

// Whether the two are equal, taking the same time for any bytes of the same length.
bool ConstantTimeEqual(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b) noexcept;

std::span<const std::uint8_t> AsBytes(std::string_view text) noexcept;
std::string ToHex(std::span<const std::uint8_t> bytes);

} // namespace mapsql
