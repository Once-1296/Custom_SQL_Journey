#include "server/server.h"

#include "client/remote.h"
#include "common/scram.h"
#include "net/protocol.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <random>

namespace mapsql
{
namespace
{

// A server on a free local port, serving a new file with the user ada (password hunter2).
class ServerTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        path_ = (std::filesystem::temp_directory_path() /
                 ("mapsql_server_test_" + std::to_string(std::random_device{}())))
                    .string();
        {
            DatabaseOptions options;
            options.password_iterations = 1000;
            std::unique_ptr<Database> database = Database::OpenPath(path_, options).Value();
            ASSERT_TRUE(database->CreateUser({"ada", MakeScramCredentials("hunter2", 1000).Value()})
                            .IsOk());
            ASSERT_TRUE(database->CreateUser({"nopassword", std::nullopt}).IsOk());
            ASSERT_TRUE(database->Flush().IsOk());
        }
        Server::Options options;
        options.path = path_;
        options.address = "127.0.0.1";
        options.port = 0;
        Result<std::unique_ptr<Server>> server = Server::Start(options);
        ASSERT_TRUE(server.IsOk()) << server.GetStatus();
        server_ = std::move(*server);
    }

    void TearDown() override
    {
        server_.reset();
        std::filesystem::remove(path_);
    }

    Result<std::unique_ptr<Connection>> Login(const std::string &user, const std::string &password)
    {
        return OpenRemote(user, "127.0.0.1", server_->Port(), password);
    }

    std::string path_;
    std::unique_ptr<Server> server_;
};

TEST_F(ServerTest, TheRightPasswordLogsIn)
{
    Result<std::unique_ptr<Connection>> connection = Login("ada", "hunter2");
    ASSERT_TRUE(connection.IsOk()) << connection.GetStatus();
    const Result<std::vector<StatementResult>> results = (*connection)->Execute("SELECT 6 * 7", {});
    ASSERT_TRUE(results.IsOk()) << results.GetStatus();
    EXPECT_EQ(results->back().rows[0][0], Value::BigInt(42));
}

TEST_F(ServerTest, AWrongPasswordAnUnknownUserAndAUserWithoutAPasswordLookAlike)
{
    for (const auto &[user, password] : std::vector<std::pair<std::string, std::string>>{
             {"ada", "hunter3"}, {"nobody", "hunter2"}, {"nopassword", ""}})
    {
        const Status status = Login(user, password).GetStatus();
        EXPECT_EQ(status.Code(), ErrorCode::kPermissionDenied) << user;
        EXPECT_EQ(status.Message(), "the user name or password is wrong") << user;
    }
}

// The challenge for `user`: its salt and iterations.
std::pair<std::string, std::uint32_t> ChallengeFor(std::uint16_t port, const std::string &user)
{
    Socket socket = Socket::Connect("127.0.0.1", port).Value();
    MessageWriter hello;
    hello.U32(kProtocolVersion);
    hello.Bytes(user);
    hello.Bytes("nonce");
    EXPECT_TRUE(SendMessage(socket, MessageType::kHello, hello).IsOk());
    Message reply = ReceiveMessage(socket).Value();
    EXPECT_EQ(reply.type, MessageType::kChallenge);
    std::string salt = reply.reader.Bytes().Value();
    return {salt, reply.reader.U32().Value()};
}

TEST_F(ServerTest, AnUnknownUsersChallengeIsAsSteadyAsARealOne)
{
    const auto real = ChallengeFor(server_->Port(), "ada");
    EXPECT_EQ(ChallengeFor(server_->Port(), "ada"), real);
    const auto unknown = ChallengeFor(server_->Port(), "nobody");
    EXPECT_EQ(ChallengeFor(server_->Port(), "nobody"), unknown);
    EXPECT_EQ(unknown.first.size(), real.first.size());
    EXPECT_EQ(unknown.second, real.second); // every user has the database's count
    EXPECT_NE(unknown.first, ChallengeFor(server_->Port(), "someone").first);
}

TEST_F(ServerTest, EachConnectionHasItsOwnSessionButSharesTheDatabase)
{
    std::unique_ptr<Connection> first = Login("ada", "hunter2").Value();
    std::unique_ptr<Connection> second = Login("ada", "hunter2").Value();
    ASSERT_TRUE(
        first->RunScript("LET x = 1; CREATE TABLE t (a BIGINT); INSERT INTO t VALUES (5)").IsOk());
    EXPECT_EQ(second->Execute("SELECT x", {}).GetStatus().Code(), ErrorCode::kNotFound);
    const Result<std::vector<StatementResult>> rows = second->Execute("SELECT a FROM t", {});
    ASSERT_TRUE(rows.IsOk()) << rows.GetStatus();
    EXPECT_EQ(rows->back().rows[0][0], Value::BigInt(5));
}

TEST_F(ServerTest, AnErrorKeepsTheConnectionOpen)
{
    std::unique_ptr<Connection> connection = Login("ada", "hunter2").Value();
    const Status status = connection->Execute("SELECT nope", {}).GetStatus();
    EXPECT_EQ(status.Code(), ErrorCode::kNotFound);
    ASSERT_TRUE(status.Span().has_value());
    EXPECT_EQ(status.Span()->offset, 7u);
    EXPECT_TRUE(connection->Execute("SELECT 1", {}).IsOk());
}

TEST_F(ServerTest, ParametersCrossTheWire)
{
    std::unique_ptr<Connection> connection = Login("ada", "hunter2").Value();
    const Result<std::vector<std::string>> names = connection->Prepare("SELECT ? || :b");
    ASSERT_TRUE(names.IsOk()) << names.GetStatus();
    EXPECT_EQ(*names, (std::vector<std::string>{"", ":b"}));
    const std::vector<Value> values = {Value::Text("x"), Value::Text("y")};
    const Result<std::vector<StatementResult>> results =
        connection->Execute("SELECT ? || :b", values);
    ASSERT_TRUE(results.IsOk()) << results.GetStatus();
    EXPECT_EQ(results->back().rows[0][0], Value::Text("xy"));
}

TEST_F(ServerTest, StatementsBeforeLoginCloseTheConnection)
{
    Socket socket = Socket::Connect("127.0.0.1", server_->Port()).Value();
    MessageWriter query;
    query.Bytes("SELECT 1");
    ASSERT_TRUE(SendMessage(socket, MessageType::kExecute, query).IsOk());
    EXPECT_EQ(ReceiveMessage(socket).GetStatus().Message(), "the connection was closed");
}

TEST_F(ServerTest, AnotherProtocolVersionIsRefused)
{
    Socket socket = Socket::Connect("127.0.0.1", server_->Port()).Value();
    MessageWriter hello;
    hello.U32(kProtocolVersion + 1);
    hello.Bytes("ada");
    hello.Bytes("nonce");
    ASSERT_TRUE(SendMessage(socket, MessageType::kHello, hello).IsOk());
    Result<Message> reply = ReceiveMessage(socket);
    ASSERT_TRUE(reply.IsOk());
    ASSERT_EQ(reply->type, MessageType::kError);
    EXPECT_EQ(ReadError(reply->reader).Message(),
              "the client speaks protocol 2, and this server speaks 1");
}

TEST_F(ServerTest, WorkSurvivesStoppingTheServer)
{
    {
        std::unique_ptr<Connection> connection = Login("ada", "hunter2").Value();
        ASSERT_TRUE(connection
                        ->RunScript("CREATE TABLE kept (a BIGINT); INSERT INTO kept "
                                    "VALUES (1), (2)")
                        .IsOk());
    }
    server_->Stop();
    std::unique_ptr<Database> database = Database::OpenPath(path_).Value();
    EXPECT_NE(database->FindTable("kept"), nullptr);
}

} // namespace
} // namespace mapsql
