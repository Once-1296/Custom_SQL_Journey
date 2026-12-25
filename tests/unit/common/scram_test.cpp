#include "common/scram.h"

#include <gtest/gtest.h>

namespace mapsql
{
namespace
{

TEST(ScramTest, TheRightPasswordLogsInAndTheServerProvesItself)
{
    const Result<ScramCredentials> credentials = MakeScramCredentials("hunter2", 1000);
    ASSERT_TRUE(credentials.IsOk());
    EXPECT_EQ(credentials->salt.size(), 16u);
    EXPECT_EQ(credentials->stored_key.size(), 32u);
    const std::string message =
        ScramAuthMessage("ada", "client-nonce", "server-nonce", credentials->salt,
                         credentials->iterations, "handshake hash");
    const ScramClientResult client =
        ScramClientProof("hunter2", credentials->salt, credentials->iterations, message);
    EXPECT_TRUE(ScramVerifyProof(*credentials, message, client.proof));
    EXPECT_EQ(client.server_signature, ScramServerSignature(*credentials, message));
}

TEST(ScramTest, AWrongPasswordOrATamperedProofIsRefused)
{
    const ScramCredentials credentials = MakeScramCredentials("hunter2", 1000).Value();
    const std::string message =
        ScramAuthMessage("ada", "c", "s", credentials.salt, credentials.iterations, "h");
    EXPECT_FALSE(ScramVerifyProof(
        credentials, message,
        ScramClientProof("hunter3", credentials.salt, credentials.iterations, message).proof));
    std::string proof =
        ScramClientProof("hunter2", credentials.salt, credentials.iterations, message).proof;
    proof[0] = static_cast<char>(proof[0] ^ 1);
    EXPECT_FALSE(ScramVerifyProof(credentials, message, proof));
    EXPECT_FALSE(ScramVerifyProof(credentials, message, "short"));
}

TEST(ScramTest, AProofDoesntWorkForAnotherExchange)
{
    // A proof captured from one login is useless with the next one's nonces: no replay.
    const ScramCredentials credentials = MakeScramCredentials("hunter2", 1000).Value();
    const std::string first =
        ScramAuthMessage("ada", "c1", "s1", credentials.salt, credentials.iterations, "h");
    const std::string second =
        ScramAuthMessage("ada", "c1", "s2", credentials.salt, credentials.iterations, "h");
    const std::string proof =
        ScramClientProof("hunter2", credentials.salt, credentials.iterations, first).proof;
    EXPECT_FALSE(ScramVerifyProof(credentials, second, proof));
}

// Channel binding: someone in the middle holds two encrypted connections with two different
// handshake hashes, so a proof made on the client's connection fails on the server's.
TEST(ScramTest, AProofDoesntWorkOnAnotherConnection)
{
    const ScramCredentials credentials = MakeScramCredentials("hunter2", 1000).Value();
    const std::string client_side = ScramAuthMessage("ada", "c", "s", credentials.salt,
                                                     credentials.iterations, "client's hash");
    const std::string server_side = ScramAuthMessage("ada", "c", "s", credentials.salt,
                                                     credentials.iterations, "server's hash");
    const ScramClientResult client =
        ScramClientProof("hunter2", credentials.salt, credentials.iterations, client_side);
    EXPECT_FALSE(ScramVerifyProof(credentials, server_side, client.proof));
    EXPECT_NE(client.server_signature, ScramServerSignature(credentials, server_side));
}

TEST(ScramTest, NewCredentialsGetAFreshSalt)
{
    const ScramCredentials a = MakeScramCredentials("same", 1000).Value();
    const ScramCredentials b = MakeScramCredentials("same", 1000).Value();
    EXPECT_NE(a.salt, b.salt);
    EXPECT_NE(a.stored_key, b.stored_key);
}

TEST(ScramTest, TheAuthMessageKeepsItsPartsApart)
{
    // Moving a character from one part to the next changes the message.
    EXPECT_NE(ScramAuthMessage("ab", "c", "s", "salt", 1, "h"),
              ScramAuthMessage("a", "bc", "s", "salt", 1, "h"));
    EXPECT_NE(ScramAuthMessage("a", "c", "s", "salt", 1, "h"),
              ScramAuthMessage("a", "c", "s", "salt", 1, "h2"));
}

} // namespace
} // namespace mapsql
