#include "net/noise.h"

#include <cassert>
#include <limits>
#include <string_view>

namespace mapsql
{
namespace
{

// Exactly 32 bytes, so it is the initial hash as it stands (Noise section 5.2).
constexpr std::string_view kNoiseProtocolName = "Noise_NX_25519_ChaChaPoly_SHA256";
static_assert(kNoiseProtocolName.size() == 32);

Status HandshakeFailed(std::string why)
{
    return Status(ErrorCode::kIoError, "the encrypted handshake failed: " + std::move(why));
}

// Noise's HKDF with two outputs (section 4.3): HMAC-SHA-256 as the extract and expand steps.
std::pair<Sha256Digest, Sha256Digest> NoiseHkdf(const Sha256Digest &chaining_key,
                                                std::span<const std::uint8_t> input)
{
    const Sha256Digest temporary = HmacSha256(chaining_key, input);
    const std::uint8_t one = 1;
    const Sha256Digest first = HmacSha256(temporary, std::span(&one, 1));
    std::array<std::uint8_t, 33> second_input{};
    std::copy(first.begin(), first.end(), second_input.begin());
    second_input[32] = 2;
    return {first, HmacSha256(temporary, second_input)};
}

} // namespace

Status NoiseCipher::CheckNonce() const
{
    // The last nonce is reserved (Noise section 5.1); nobody sends 2^64 messages anyway.
    if (nonce_ == std::numeric_limits<std::uint64_t>::max())
    {
        return Status(ErrorCode::kIoError, "the connection has used up its encryption key");
    }
    return Status::Ok();
}

// Four zero bytes, then the counter, little-endian (ChaChaPoly in Noise section 12.3).
ChaChaNonce NoiseCipher::Nonce() const noexcept
{
    ChaChaNonce nonce{};
    for (std::size_t i = 0; i < 8; ++i)
    {
        nonce[4 + i] = static_cast<std::uint8_t>(nonce_ >> (8 * i));
    }
    return nonce;
}

Status NoiseCipher::Encrypt(std::span<const std::uint8_t> associated_data,
                            std::span<const std::uint8_t> plaintext, std::vector<std::uint8_t> &out)
{
    if (!has_key_)
    {
        out.insert(out.end(), plaintext.begin(), plaintext.end());
        return Status::Ok();
    }
    MAPSQL_RETURN_IF_ERROR(CheckNonce());
    AeadSeal(key_, Nonce(), associated_data, plaintext, out);
    ++nonce_;
    return Status::Ok();
}

Status NoiseCipher::Decrypt(std::span<const std::uint8_t> associated_data,
                            std::span<const std::uint8_t> ciphertext,
                            std::vector<std::uint8_t> &out)
{
    if (!has_key_)
    {
        out.insert(out.end(), ciphertext.begin(), ciphertext.end());
        return Status::Ok();
    }
    MAPSQL_RETURN_IF_ERROR(CheckNonce());
    if (!AeadOpen(key_, Nonce(), associated_data, ciphertext, out))
    {
        return Status(ErrorCode::kIoError,
                      "a message was changed on the way (it failed its integrity check)");
    }
    ++nonce_;
    return Status::Ok();
}

NoiseHandshake::NoiseHandshake(bool client, std::span<const std::uint8_t> prologue,
                               X25519KeyPair ephemeral)
    : client_(client), ephemeral_(ephemeral)
{
    std::copy(kNoiseProtocolName.begin(), kNoiseProtocolName.end(), hash_.begin());
    chaining_key_ = hash_;
    MixHash(prologue);
}

NoiseHandshake NoiseHandshake::Client(std::span<const std::uint8_t> prologue,
                                      X25519KeyPair ephemeral)
{
    return NoiseHandshake(true, prologue, ephemeral);
}

NoiseHandshake NoiseHandshake::Server(std::span<const std::uint8_t> prologue,
                                      X25519KeyPair static_key, X25519KeyPair ephemeral)
{
    NoiseHandshake handshake(false, prologue, ephemeral);
    handshake.static_ = static_key;
    handshake.server_key_ = static_key.public_key;
    return handshake;
}

void NoiseHandshake::MixHash(std::span<const std::uint8_t> data)
{
    Sha256 hash;
    hash.Update(hash_);
    hash.Update(data);
    hash_ = hash.Finish();
}

void NoiseHandshake::MixKey(std::span<const std::uint8_t> input)
{
    const auto [chaining_key, key] = NoiseHkdf(chaining_key_, input);
    chaining_key_ = chaining_key;
    cipher_ = NoiseCipher(key);
}

Status NoiseHandshake::MixDh(const X25519Key &private_key, const X25519Key &public_key)
{
    const X25519Key shared = X25519(private_key, public_key);
    // An all-zero result means the other side sent a key of low order, which no honest side does.
    std::uint8_t any = 0;
    for (const std::uint8_t byte : shared)
    {
        any = static_cast<std::uint8_t>(any | byte);
    }
    if (any == 0)
    {
        return HandshakeFailed("the other side sent a key that can't be used");
    }
    MixKey(shared);
    return Status::Ok();
}

Status NoiseHandshake::EncryptAndHash(std::span<const std::uint8_t> plaintext,
                                      std::vector<std::uint8_t> &out)
{
    const std::size_t start = out.size();
    MAPSQL_RETURN_IF_ERROR(cipher_.Encrypt(hash_, plaintext, out));
    MixHash(std::span(out).subspan(start));
    return Status::Ok();
}

Status NoiseHandshake::DecryptAndHash(std::span<const std::uint8_t> ciphertext,
                                      std::vector<std::uint8_t> &out)
{
    MAPSQL_RETURN_IF_ERROR(cipher_.Decrypt(hash_, ciphertext, out));
    MixHash(ciphertext);
    return Status::Ok();
}

std::vector<std::uint8_t> NoiseHandshake::WriteFirst(std::span<const std::uint8_t> payload)
{
    assert(client_ && step_ == Step::kFirst);
    // e
    std::vector<std::uint8_t> message(ephemeral_.public_key.begin(), ephemeral_.public_key.end());
    MixHash(ephemeral_.public_key);
    // No key yet, so the payload goes in the clear; it can't fail.
    static_cast<void>(EncryptAndHash(payload, message));
    step_ = Step::kSecond;
    return message;
}

Result<std::vector<std::uint8_t>> NoiseHandshake::ReadFirst(std::span<const std::uint8_t> message)
{
    assert(!client_ && step_ == Step::kFirst);
    if (message.size() < kFirstSize)
    {
        return HandshakeFailed("the first message is too short");
    }
    // e
    std::copy(message.begin(), message.begin() + 32, remote_ephemeral_.begin());
    MixHash(remote_ephemeral_);
    std::vector<std::uint8_t> payload;
    MAPSQL_RETURN_IF_ERROR(DecryptAndHash(message.subspan(32), payload));
    step_ = Step::kSecond;
    return payload;
}

Result<std::vector<std::uint8_t>> NoiseHandshake::WriteSecond(std::span<const std::uint8_t> payload)
{
    assert(!client_ && step_ == Step::kSecond);
    // e
    std::vector<std::uint8_t> message(ephemeral_.public_key.begin(), ephemeral_.public_key.end());
    MixHash(ephemeral_.public_key);
    // ee
    MAPSQL_RETURN_IF_ERROR(MixDh(ephemeral_.private_key, remote_ephemeral_));
    // s
    MAPSQL_RETURN_IF_ERROR(EncryptAndHash(static_.public_key, message));
    // es: the server's half is its long-term key with the client's fresh one.
    MAPSQL_RETURN_IF_ERROR(MixDh(static_.private_key, remote_ephemeral_));
    MAPSQL_RETURN_IF_ERROR(EncryptAndHash(payload, message));
    step_ = Step::kDone;
    return message;
}

Result<std::vector<std::uint8_t>> NoiseHandshake::ReadSecond(std::span<const std::uint8_t> message)
{
    assert(client_ && step_ == Step::kSecond);
    if (message.size() < kSecondSize + kAeadTagSize)
    {
        return HandshakeFailed("the second message is too short");
    }
    // e
    std::copy(message.begin(), message.begin() + 32, remote_ephemeral_.begin());
    MixHash(remote_ephemeral_);
    // ee
    MAPSQL_RETURN_IF_ERROR(MixDh(ephemeral_.private_key, remote_ephemeral_));
    // s: encrypted now, so 32 bytes and a tag.
    std::vector<std::uint8_t> server_key;
    if (!DecryptAndHash(message.subspan(32, 48), server_key).IsOk())
    {
        return HandshakeFailed("the server's key doesn't decrypt");
    }
    std::copy(server_key.begin(), server_key.end(), server_key_.begin());
    // es: the client's half is its fresh key with the server's long-term one.
    MAPSQL_RETURN_IF_ERROR(MixDh(ephemeral_.private_key, server_key_));
    std::vector<std::uint8_t> payload;
    if (!DecryptAndHash(message.subspan(kSecondSize), payload).IsOk())
    {
        return HandshakeFailed("the second message doesn't decrypt");
    }
    step_ = Step::kDone;
    return payload;
}

NoiseTransport NoiseHandshake::Finish() const
{
    assert(step_ == Step::kDone);
    const auto [first, second] = NoiseHkdf(chaining_key_, {});
    NoiseTransport transport;
    // The first key is for messages from the client (the initiator), the second for its replies.
    transport.send = NoiseCipher(client_ ? first : second);
    transport.receive = NoiseCipher(client_ ? second : first);
    transport.handshake_hash = hash_;
    transport.server_key = server_key_;
    return transport;
}

} // namespace mapsql
