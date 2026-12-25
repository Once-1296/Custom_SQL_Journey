#pragma once

// SCRAM-SHA-256 (RFC 5802, RFC 7677): logging in without the password crossing the network or
// being stored. For each user the server keeps a salt, an iteration count, StoredKey and
// ServerKey:
//
//   SaltedPassword = PBKDF2-HMAC-SHA-256(password, salt, iterations)
//   ClientKey = HMAC(SaltedPassword, "Client Key")    StoredKey = SHA-256(ClientKey)
//   ServerKey = HMAC(SaltedPassword, "Server Key")
//
// A login exchanges nonces from both sides; both compute the same AuthMessage from what was
// exchanged. The client proves it knows ClientKey with ClientProof = ClientKey XOR
// HMAC(StoredKey, AuthMessage); the server checks that SHA-256(ClientProof XOR
// HMAC(StoredKey, AuthMessage)) is StoredKey, and proves itself with HMAC(ServerKey,
// AuthMessage). A captured exchange can't be replayed, since the nonces change every time.
//
// The AuthMessage also holds the encrypted connection's handshake hash (net/noise.h), as
// SCRAM's channel binding does with TLS: a proof only works on the connection it was made for,
// so someone in the middle, who has two connections with two different hashes, can't pass it on.

#include "common/status.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace mapsql
{

inline constexpr std::uint32_t kDefaultPasswordIterations = 100'000;

struct ScramCredentials
{
    std::string salt; // 16 random bytes
    std::uint32_t iterations = kDefaultPasswordIterations;
    std::string stored_key; // 32 bytes
    std::string server_key; // 32 bytes

    bool operator==(const ScramCredentials &) const = default;
};

// New credentials for a password, with a fresh salt.
Result<ScramCredentials> MakeScramCredentials(std::string_view password, std::uint32_t iterations);

// What both sides sign: the user, both nonces, the salt, the iteration count and the
// connection's handshake hash.
std::string ScramAuthMessage(std::string_view user, std::string_view client_nonce,
                             std::string_view server_nonce, std::string_view salt,
                             std::uint32_t iterations, std::string_view channel_binding);

struct ScramClientResult
{
    std::string proof;            // to send
    std::string server_signature; // to expect back
};

// The client's side: the proof for this AuthMessage, and the signature the real server will send.
ScramClientResult ScramClientProof(std::string_view password, std::string_view salt,
                                   std::uint32_t iterations, std::string_view auth_message);

// The server's side.
bool ScramVerifyProof(const ScramCredentials &credentials, std::string_view auth_message,
                      std::string_view proof);
std::string ScramServerSignature(const ScramCredentials &credentials,
                                 std::string_view auth_message);

// `count` random bytes, for nonces and salts.
Result<std::string> RandomString(std::size_t count);

} // namespace mapsql
