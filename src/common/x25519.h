#pragma once

// X25519 (RFC 7748): Diffie-Hellman over Curve25519. Each side picks a random private key and
// sends its public key, X25519(private, 9); both then compute the same shared secret,
// X25519(own private key, other side's public key), which nobody watching can. The server's
// encryption (net/noise.h) is built on it.
//
// Written after TweetNaCl: numbers modulo 2^255 - 19 in sixteen limbs of 16 bits, and a
// Montgomery ladder that does the same work, with the same memory accesses, whatever the private
// key's bits are, so its timing doesn't give them away.

#include "common/status.h"

#include <array>
#include <cstdint>

namespace mapsql
{

using X25519Key = std::array<std::uint8_t, 32>;

// X25519(scalar, u-coordinate), with the scalar clamped and the top bit of u ignored as RFC 7748
// says.
X25519Key X25519(const X25519Key &scalar, const X25519Key &point) noexcept;

// The public key of a private key: X25519(private_key, 9).
X25519Key X25519PublicKey(const X25519Key &private_key) noexcept;

struct X25519KeyPair
{
    X25519Key private_key{};
    X25519Key public_key{};

    static X25519KeyPair FromPrivate(const X25519Key &private_key) noexcept
    {
        return {private_key, X25519PublicKey(private_key)};
    }
};

// A new key pair from the operating system's random source.
Result<X25519KeyPair> MakeX25519KeyPair();

} // namespace mapsql
