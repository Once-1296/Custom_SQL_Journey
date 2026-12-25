#pragma once

// The handshake that encrypts the wire protocol: Noise_NX_25519_ChaChaPoly_SHA256, the NX
// pattern of the Noise Protocol Framework (https://noiseprotocol.org/noise.html, revision 34)
// with X25519, ChaCha20-Poly1305 and SHA-256.
//
//   -> e                  the client sends a fresh public key
//   <- e, ee, s, es       the server sends a fresh public key and, encrypted, its long-term one
//
// Each side mixes the Diffie-Hellman results (ee: both fresh keys; es: the client's fresh key
// with the server's long-term key) into a chaining key, and finally splits it into two keys, one
// for each direction. Someone watching learns nothing; someone in the middle can make two
// handshakes, one with each side, but then the two sides' handshake hashes differ. The login
// signs the hash (common/scram.h), so it fails, and a client that pins the server's long-term key
// notices even sooner. The fresh keys are thrown away afterwards, so a key stolen later can't
// decrypt recorded traffic (forward secrecy).

#include "common/chacha20_poly1305.h"
#include "common/crypto.h"
#include "common/status.h"
#include "common/x25519.h"

#include <cstdint>
#include <span>
#include <vector>

namespace mapsql
{

// One direction's key and message counter (Noise's CipherState). The counter is the nonce, so
// no two messages share one; the receiver counts the same way, so a replayed, dropped or
// reordered message fails to decrypt.
class NoiseCipher
{
public:
    NoiseCipher() = default;
    explicit NoiseCipher(const ChaChaKey &key) noexcept : key_(key), has_key_(true) {}

    bool HasKey() const noexcept { return has_key_; }
    // Appends the ciphertext and tag (or, without a key, the plaintext) to `out`.
    Status Encrypt(std::span<const std::uint8_t> associated_data,
                   std::span<const std::uint8_t> plaintext, std::vector<std::uint8_t> &out);
    // kIoError "a message was changed on the way" when it doesn't authenticate.
    Status Decrypt(std::span<const std::uint8_t> associated_data,
                   std::span<const std::uint8_t> ciphertext, std::vector<std::uint8_t> &out);

private:
    Status CheckNonce() const;
    ChaChaNonce Nonce() const noexcept;

    ChaChaKey key_{};
    bool has_key_ = false;
    std::uint64_t nonce_ = 0;
};

// What a finished handshake gives both sides.
struct NoiseTransport
{
    NoiseCipher send;
    NoiseCipher receive;
    Sha256Digest handshake_hash{}; // the same on both sides only if nobody interfered
    X25519Key server_key{};        // the server's long-term public key
};

// One side of the NX handshake. The client calls WriteFirst then ReadSecond; the server
// ReadFirst then WriteSecond; then both call Finish. Messages carry a payload: the first in the
// clear (but covered by the handshake hash), the second encrypted.
class NoiseHandshake
{
public:
    static constexpr std::size_t kFirstSize = 32;       // plus the payload
    static constexpr std::size_t kSecondSize = 32 + 48; // plus the payload and its tag

    // `ephemeral` is a fresh key pair (tests pass fixed ones); `prologue` is data both sides must
    // agree on, such as the protocol version.
    static NoiseHandshake Client(std::span<const std::uint8_t> prologue, X25519KeyPair ephemeral);
    static NoiseHandshake Server(std::span<const std::uint8_t> prologue, X25519KeyPair static_key,
                                 X25519KeyPair ephemeral);

    std::vector<std::uint8_t> WriteFirst(std::span<const std::uint8_t> payload);
    // kIoError for a message that is too short or carries an unusable key.
    Result<std::vector<std::uint8_t>> ReadFirst(std::span<const std::uint8_t> message);
    Result<std::vector<std::uint8_t>> WriteSecond(std::span<const std::uint8_t> payload);
    // kIoError for a message that is too short, doesn't decrypt or carries an unusable key.
    Result<std::vector<std::uint8_t>> ReadSecond(std::span<const std::uint8_t> message);

    // The transport ciphers, after the second message.
    NoiseTransport Finish() const;

private:
    enum class Step
    {
        kFirst,
        kSecond,
        kDone,
    };

    NoiseHandshake(bool client, std::span<const std::uint8_t> prologue, X25519KeyPair ephemeral);
    void MixHash(std::span<const std::uint8_t> data);
    void MixKey(std::span<const std::uint8_t> input);
    // MixKey with a Diffie-Hellman result; kIoError if the other side's key gave all zeros.
    Status MixDh(const X25519Key &private_key, const X25519Key &public_key);
    Status EncryptAndHash(std::span<const std::uint8_t> plaintext, std::vector<std::uint8_t> &out);
    Status DecryptAndHash(std::span<const std::uint8_t> ciphertext, std::vector<std::uint8_t> &out);

    bool client_;
    Step step_ = Step::kFirst;
    Sha256Digest chaining_key_{};
    Sha256Digest hash_{};
    NoiseCipher cipher_;
    X25519KeyPair static_{}; // the server's
    X25519KeyPair ephemeral_{};
    X25519Key remote_ephemeral_{};
    X25519Key server_key_{};
};

} // namespace mapsql
