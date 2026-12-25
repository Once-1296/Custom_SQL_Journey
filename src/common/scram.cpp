#include "common/scram.h"

#include "common/crypto.h"

#include <vector>

namespace mapsql
{
namespace
{

std::string Hmac(std::string_view key, std::string_view message)
{
    const Sha256Digest digest = HmacSha256(AsBytes(key), AsBytes(message));
    return std::string(digest.begin(), digest.end());
}

std::string Hash(std::string_view bytes)
{
    const Sha256Digest digest = Sha256::Of(bytes);
    return std::string(digest.begin(), digest.end());
}

std::string Xor(std::string_view a, std::string_view b)
{
    std::string out(a);
    for (std::size_t i = 0; i < out.size() && i < b.size(); ++i)
    {
        out[i] = static_cast<char>(out[i] ^ b[i]);
    }
    return out;
}

} // namespace

Result<std::string> RandomString(std::size_t count)
{
    std::vector<std::uint8_t> bytes(count);
    MAPSQL_RETURN_IF_ERROR(RandomBytes(bytes));
    return std::string(bytes.begin(), bytes.end());
}

Result<ScramCredentials> MakeScramCredentials(std::string_view password, std::uint32_t iterations)
{
    ScramCredentials credentials;
    MAPSQL_ASSIGN_OR_RETURN(credentials.salt, RandomString(16));
    credentials.iterations = iterations;
    const std::string salted = Pbkdf2Sha256(password, AsBytes(credentials.salt), iterations, 32);
    credentials.stored_key = Hash(Hmac(salted, "Client Key"));
    credentials.server_key = Hmac(salted, "Server Key");
    return credentials;
}

std::string ScramAuthMessage(std::string_view user, std::string_view client_nonce,
                             std::string_view server_nonce, std::string_view salt,
                             std::uint32_t iterations, std::string_view channel_binding)
{
    // Each part with its length first, so no two exchanges give the same message.
    std::string message = "MAPSQL-SCRAM-SHA-256-PLUS";
    const std::string count = std::to_string(iterations);
    for (const std::string_view part :
         {user, client_nonce, server_nonce, salt, std::string_view(count), channel_binding})
    {
        message += std::to_string(part.size()) + ":";
        message += part;
    }
    return message;
}

ScramClientResult ScramClientProof(std::string_view password, std::string_view salt,
                                   std::uint32_t iterations, std::string_view auth_message)
{
    const std::string salted = Pbkdf2Sha256(password, AsBytes(salt), iterations, 32);
    const std::string client_key = Hmac(salted, "Client Key");
    const std::string stored_key = Hash(client_key);
    return {Xor(client_key, Hmac(stored_key, auth_message)),
            Hmac(Hmac(salted, "Server Key"), auth_message)};
}

bool ScramVerifyProof(const ScramCredentials &credentials, std::string_view auth_message,
                      std::string_view proof)
{
    if (proof.size() != 32)
    {
        return false;
    }
    const std::string client_key = Xor(proof, Hmac(credentials.stored_key, auth_message));
    return ConstantTimeEqual(AsBytes(Hash(client_key)), AsBytes(credentials.stored_key));
}

std::string ScramServerSignature(const ScramCredentials &credentials, std::string_view auth_message)
{
    return Hmac(credentials.server_key, auth_message);
}

} // namespace mapsql
