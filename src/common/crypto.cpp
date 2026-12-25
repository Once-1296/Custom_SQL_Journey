#include "common/crypto.h"

#include <algorithm>
#include <cstring>
#include <fstream>

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
// bcrypt.h needs windows.h's types first (this comment keeps clang-format from sorting them).
#include <bcrypt.h>
#endif

namespace mapsql
{
namespace
{

constexpr std::array<std::uint32_t, 64> kRounds = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

constexpr std::uint32_t Rotate(std::uint32_t x, int n) noexcept
{
    return (x >> n) | (x << (32 - n));
}

} // namespace

Sha256::Sha256() noexcept
    : state_{0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
             0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19}
{
}

void Sha256::Compress(const std::uint8_t *block) noexcept
{
    std::array<std::uint32_t, 64> w{};
    for (int i = 0; i < 16; ++i)
    {
        w[static_cast<std::size_t>(i)] =
            (std::uint32_t{block[4 * i]} << 24) | (std::uint32_t{block[4 * i + 1]} << 16) |
            (std::uint32_t{block[4 * i + 2]} << 8) | std::uint32_t{block[4 * i + 3]};
    }
    for (std::size_t i = 16; i < 64; ++i)
    {
        const std::uint32_t s0 = Rotate(w[i - 15], 7) ^ Rotate(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const std::uint32_t s1 = Rotate(w[i - 2], 17) ^ Rotate(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    std::uint32_t a = state_[0], b = state_[1], c = state_[2], d = state_[3];
    std::uint32_t e = state_[4], f = state_[5], g = state_[6], h = state_[7];
    for (std::size_t i = 0; i < 64; ++i)
    {
        const std::uint32_t s1 = Rotate(e, 6) ^ Rotate(e, 11) ^ Rotate(e, 25);
        const std::uint32_t choose = (e & f) ^ (~e & g);
        const std::uint32_t t1 = h + s1 + choose + kRounds[i] + w[i];
        const std::uint32_t s0 = Rotate(a, 2) ^ Rotate(a, 13) ^ Rotate(a, 22);
        const std::uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
        const std::uint32_t t2 = s0 + majority;
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    state_[0] += a;
    state_[1] += b;
    state_[2] += c;
    state_[3] += d;
    state_[4] += e;
    state_[5] += f;
    state_[6] += g;
    state_[7] += h;
}

void Sha256::Update(std::span<const std::uint8_t> bytes) noexcept
{
    if (bytes.empty())
    {
        return; // its data() may be null, which memcpy mustn't get even for no bytes
    }
    length_ += bytes.size();
    std::size_t at = 0;
    if (buffered_ > 0)
    {
        const std::size_t take = std::min(bytes.size(), 64 - buffered_);
        std::memcpy(buffer_.data() + buffered_, bytes.data(), take);
        buffered_ += take;
        at = take;
        if (buffered_ < 64)
        {
            return;
        }
        Compress(buffer_.data());
        buffered_ = 0;
    }
    for (; at + 64 <= bytes.size(); at += 64)
    {
        Compress(bytes.data() + at);
    }
    std::memcpy(buffer_.data(), bytes.data() + at, bytes.size() - at);
    buffered_ = bytes.size() - at;
}

void Sha256::Update(std::string_view text) noexcept
{
    Update(AsBytes(text));
}

Sha256Digest Sha256::Finish() noexcept
{
    const std::uint64_t bits = length_ * 8;
    const std::uint8_t one = 0x80;
    Update(std::span(&one, 1));
    const std::uint8_t zero = 0;
    while (buffered_ != 56)
    {
        Update(std::span(&zero, 1));
    }
    std::array<std::uint8_t, 8> size{};
    for (int i = 0; i < 8; ++i)
    {
        size[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(bits >> (56 - 8 * i));
    }
    Update(size);
    Sha256Digest digest{};
    for (std::size_t i = 0; i < 8; ++i)
    {
        for (std::size_t j = 0; j < 4; ++j)
        {
            digest[4 * i + j] = static_cast<std::uint8_t>(state_[i] >> (24 - 8 * j));
        }
    }
    return digest;
}

Sha256Digest Sha256::Of(std::span<const std::uint8_t> bytes) noexcept
{
    Sha256 hash;
    hash.Update(bytes);
    return hash.Finish();
}

Sha256Digest Sha256::Of(std::string_view text) noexcept
{
    return Of(AsBytes(text));
}

Sha256Digest HmacSha256(std::span<const std::uint8_t> key,
                        std::span<const std::uint8_t> message) noexcept
{
    std::array<std::uint8_t, 64> block{};
    if (key.size() > 64)
    {
        const Sha256Digest hashed = Sha256::Of(key);
        std::copy(hashed.begin(), hashed.end(), block.begin());
    }
    else
    {
        std::copy(key.begin(), key.end(), block.begin());
    }
    std::array<std::uint8_t, 64> inner{};
    std::array<std::uint8_t, 64> outer{};
    for (std::size_t i = 0; i < 64; ++i)
    {
        inner[i] = static_cast<std::uint8_t>(block[i] ^ 0x36);
        outer[i] = static_cast<std::uint8_t>(block[i] ^ 0x5c);
    }
    Sha256 first;
    first.Update(inner);
    first.Update(message);
    const Sha256Digest inner_digest = first.Finish();
    Sha256 second;
    second.Update(outer);
    second.Update(inner_digest);
    return second.Finish();
}

std::string Pbkdf2Sha256(std::string_view password, std::span<const std::uint8_t> salt,
                         std::uint32_t iterations, std::size_t length)
{
    std::string out;
    const std::span<const std::uint8_t> key = AsBytes(password);
    for (std::uint32_t block = 1; out.size() < length; ++block)
    {
        std::string first(salt.begin(), salt.end());
        for (int shift = 24; shift >= 0; shift -= 8)
        {
            first += static_cast<char>(static_cast<std::uint8_t>(block >> shift));
        }
        Sha256Digest u = HmacSha256(key, AsBytes(first));
        Sha256Digest t = u;
        for (std::uint32_t i = 1; i < iterations; ++i)
        {
            u = HmacSha256(key, u);
            for (std::size_t j = 0; j < t.size(); ++j)
            {
                t[j] ^= u[j];
            }
        }
        out.append(t.begin(), t.end());
    }
    out.resize(length);
    return out;
}

Status RandomBytes(std::span<std::uint8_t> out)
{
#ifdef _WIN32
    if (BCryptGenRandom(nullptr, out.data(), static_cast<ULONG>(out.size()),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
    {
        return Status(ErrorCode::kIoError, "can't read random bytes from the system");
    }
    return Status::Ok();
#else
    std::ifstream source("/dev/urandom", std::ios::binary);
    if (!source.read(reinterpret_cast<char *>(out.data()),
                     static_cast<std::streamsize>(out.size())))
    {
        return Status(ErrorCode::kIoError, "can't read random bytes from /dev/urandom");
    }
    return Status::Ok();
#endif
}

bool ConstantTimeEqual(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b) noexcept
{
    if (a.size() != b.size())
    {
        return false;
    }
    std::uint8_t difference = 0;
    for (std::size_t i = 0; i < a.size(); ++i)
    {
        difference = static_cast<std::uint8_t>(difference | (a[i] ^ b[i]));
    }
    return difference == 0;
}

std::span<const std::uint8_t> AsBytes(std::string_view text) noexcept
{
    return {reinterpret_cast<const std::uint8_t *>(text.data()), text.size()};
}

std::string ToHex(std::span<const std::uint8_t> bytes)
{
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string hex;
    for (const std::uint8_t byte : bytes)
    {
        hex += kDigits[byte >> 4];
        hex += kDigits[byte & 0xF];
    }
    return hex;
}

} // namespace mapsql
