#include "server/server.h"

#include "client/remote.h"
#include "common/scram.h"
#include "net/protocol.h"
#include "net/secure_channel.h"
#include "storage/page_store.h"
#include "support/fault_injecting_file.h"
#include "support/held_sync_file.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <random>
#include <thread>
#include <vector>

namespace mapsql
{
namespace
{

using std::chrono::milliseconds;

// A server on a free local port, serving a new file with the users ada (password hunter2, who
// may create tables), bob (swordfish, a superuser) and nopassword.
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
            ASSERT_TRUE(
                database->CreateUser({"bob", MakeScramCredentials("swordfish", 1000).Value(), true})
                    .IsOk());
            ASSERT_TRUE(database->CreateUser({"nopassword", std::nullopt}).IsOk());
            ASSERT_TRUE(database->Grant({"ada", "", Privilege::kCreate}).IsOk());
            ASSERT_TRUE(database->Flush().IsOk());
        }
        Restart();
    }

    void TearDown() override
    {
        server_.reset();
        std::filesystem::remove(path_);
    }

    // Starts the server again (on a new port), with these limits.
    void Restart(const ServerLimits &limits = {}, std::uint32_t features = kFeatureBatch)
    {
        server_.reset();
        Server::Options options;
        options.path = path_;
        options.address = "127.0.0.1";
        options.port = 0;
        options.limits = limits;
        options.features = features;
        Result<std::unique_ptr<Server>> server = Server::Start(options);
        ASSERT_TRUE(server.IsOk()) << server.GetStatus();
        server_ = std::move(*server);
    }

    Result<std::unique_ptr<Connection>> Login(const std::string &user, const std::string &password,
                                              const std::optional<X25519Key> &key = {},
                                              const RemoteOptions &options = {})
    {
        return OpenRemote(user, "127.0.0.1", server_->Port(), password, key, options);
    }

    // A connection that has done the encrypted handshake and nothing more.
    SecureStream Handshaken()
    {
        return SecureStream::Connect("127.0.0.1", server_->Port(), std::nullopt).Value();
    }

    // A connection with nothing done at all.
    Socket Raw() { return Socket::Connect("127.0.0.1", server_->Port()).Value(); }

    // The challenge for `user`: its salt and iterations.
    std::pair<std::string, std::uint32_t> ChallengeFor(const std::string &user)
    {
        SecureStream stream = Handshaken();
        MessageWriter hello;
        hello.Bytes(user);
        hello.Bytes("nonce");
        EXPECT_TRUE(stream.Write(MessageType::kHello, hello).IsOk());
        Message reply = stream.Read().Value();
        EXPECT_EQ(reply.type, MessageType::kChallenge);
        std::string salt = reply.reader.Bytes().Value();
        return {salt, reply.reader.U32().Value()};
    }

    std::string path_;
    std::unique_ptr<Server> server_;
};

std::string ClosedMessage(Socket &socket)
{
    return ReadMessage(socket).GetStatus().Message();
}

// ----- Logging in ---------------------------------------------------------------------------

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

TEST_F(ServerTest, AnUnknownUsersChallengeIsAsSteadyAsARealOne)
{
    const auto real = ChallengeFor("ada");
    EXPECT_EQ(ChallengeFor("ada"), real);
    const auto unknown = ChallengeFor("nobody");
    EXPECT_EQ(ChallengeFor("nobody"), unknown);
    EXPECT_EQ(unknown.first.size(), real.first.size());
    EXPECT_EQ(unknown.second, real.second); // every user has the database's count
    EXPECT_NE(unknown.first, ChallengeFor("someone").first);
}

// The secret behind made-up salts is kept in the file, so a restart doesn't change them, as it
// doesn't change real users' salts: watching across restarts tells nobody which names exist.
TEST_F(ServerTest, AnUnknownUsersChallengeStaysTheSameAfterARestart)
{
    const auto real = ChallengeFor("ada");
    const auto unknown = ChallengeFor("nobody");
    Restart();
    EXPECT_EQ(ChallengeFor("ada"), real);
    EXPECT_EQ(ChallengeFor("nobody"), unknown);
}

// The proof must sign this connection's handshake hash: one made for another connection (as a
// man in the middle would pass on) is a wrong password.
TEST_F(ServerTest, AProofForAnotherConnectionIsRefused)
{
    SecureStream stream = Handshaken();
    MessageWriter hello;
    hello.Bytes("ada");
    hello.Bytes("nonce");
    ASSERT_TRUE(stream.Write(MessageType::kHello, hello).IsOk());
    Message challenge = stream.Read().Value();
    const std::string salt = challenge.reader.Bytes().Value();
    const std::uint32_t iterations = challenge.reader.U32().Value();
    const std::string server_nonce = challenge.reader.Bytes().Value();
    const std::string other_binding(32, 'x');
    const std::string auth =
        ScramAuthMessage("ada", "nonce", server_nonce, salt, iterations, other_binding);
    MessageWriter proof;
    proof.Bytes(ScramClientProof("hunter2", salt, iterations, auth).proof);
    ASSERT_TRUE(stream.Write(MessageType::kProof, proof).IsOk());
    Message reply = stream.Read().Value();
    ASSERT_EQ(reply.type, MessageType::kError);
    EXPECT_EQ(ReadError(reply.reader).Message(), "the user name or password is wrong");
}

// ----- The server's key ---------------------------------------------------------------------

TEST_F(ServerTest, TheServerKeepsItsKeyAcrossRestarts)
{
    const X25519Key key = server_->Key();
    Restart();
    EXPECT_EQ(server_->Key(), key);
    EXPECT_EQ(Handshaken().Channel().ServerKey(), key);
}

TEST_F(ServerTest, APinnedKeyLetsTheClientIn)
{
    Result<std::unique_ptr<Connection>> connection = Login("ada", "hunter2", server_->Key());
    ASSERT_TRUE(connection.IsOk()) << connection.GetStatus();
}

TEST_F(ServerTest, AServerWithAnotherKeyIsRefused)
{
    X25519Key other = server_->Key();
    other[0] ^= 1;
    const Status status = Login("ada", "hunter2", other).GetStatus();
    EXPECT_EQ(status.Code(), ErrorCode::kPermissionDenied);
    EXPECT_EQ(status.Message(), "the server's key is " + ServerKeyText(server_->Key()) +
                                    ", not the one the URI names: it may not be the server it "
                                    "claims to be");
}

// ----- Sessions and statements --------------------------------------------------------------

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

TEST_F(ServerTest, MessagesLargerThanARecordCrossBothWays)
{
    std::unique_ptr<Connection> connection = Login("ada", "hunter2").Value();
    const std::string big(300'000, 'z');
    const std::vector<Value> values = {Value::Text(big)};
    const Result<std::vector<StatementResult>> results = connection->Execute("SELECT ?", values);
    ASSERT_TRUE(results.IsOk()) << results.GetStatus();
    EXPECT_EQ(results->back().rows[0][0], Value::Text(big));
}

// A connection runs as the user who logged in: ada isn't a superuser, bob is.
TEST_F(ServerTest, OnlyASuperuserManagesUsersOverTheNetwork)
{
    std::unique_ptr<Connection> ada = Login("ada", "hunter2").Value();
    const Status status = ada->RunScript("CREATE USER eve WITH SUPERUSER PASSWORD 'x'").GetStatus();
    EXPECT_EQ(status.Code(), ErrorCode::kPermissionDenied);
    EXPECT_EQ(status.Message(), "only a superuser can create users");
    EXPECT_TRUE(ada->RunScript("ALTER USER ada WITH PASSWORD 'changed'").IsOk());
    std::unique_ptr<Connection> bob = Login("bob", "swordfish").Value();
    EXPECT_TRUE(bob->RunScript("CREATE USER eve WITH PASSWORD 'x'").IsOk());
    EXPECT_TRUE(Login("ada", "changed").IsOk());
}

TEST_F(ServerTest, ADroppedUsersConnectionIsClosed)
{
    std::unique_ptr<Connection> ada = Login("ada", "hunter2").Value();
    std::unique_ptr<Connection> bob = Login("bob", "swordfish").Value();
    ASSERT_TRUE(bob->RunScript("DROP USER ada").IsOk());
    const Status status = ada->Execute("SELECT 1", {}).GetStatus();
    EXPECT_EQ(status.Code(), ErrorCode::kPermissionDenied);
    EXPECT_EQ(status.Message(), "the user ada no longer exists");
    EXPECT_EQ(ada->Execute("SELECT 1", {}).GetStatus().Message(), "the connection was closed");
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

// ----- Batches and group commit -------------------------------------------------------------

std::vector<std::vector<Value>> Rows(std::initializer_list<std::int64_t> keys)
{
    std::vector<std::vector<Value>> rows;
    for (const std::int64_t key : keys)
    {
        rows.push_back({Value::BigInt(key), Value::Text("row " + std::to_string(key))});
    }
    return rows;
}

std::int64_t CountOf(Connection &connection, const std::string &table)
{
    const Result<std::vector<StatementResult>> results =
        connection.Execute("SELECT count(*) FROM " + table, {});
    EXPECT_TRUE(results.IsOk()) << results.GetStatus();
    return results.IsOk() ? results->back().rows[0][0].GetInteger() : -1;
}

TEST_F(ServerTest, ABatchCrossesAsOneMessageAndRunsAsOneStatement)
{
    std::unique_ptr<Connection> connection = Login("ada", "hunter2").Value();
    ASSERT_TRUE(connection->RunScript("CREATE TABLE t (id BIGINT PRIMARY KEY, v TEXT)").IsOk());
    const Result<StatementResult> inserted =
        connection->ExecuteBatch("INSERT INTO t VALUES (?, ?)", Rows({1, 2, 3}));
    ASSERT_TRUE(inserted.IsOk()) << inserted.GetStatus();
    EXPECT_EQ(inserted->changed, 3u);
    EXPECT_EQ(inserted->text, "INSERT 3");
    // A key that is there already: the whole batch changes nothing.
    EXPECT_EQ(
        connection->ExecuteBatch("INSERT INTO t VALUES (?, ?)", Rows({4, 2, 5})).GetStatus().Code(),
        ErrorCode::kConstraintViolation);
    EXPECT_EQ(CountOf(*connection, "t"), 3);
    // Inside a transaction it is one statement of it.
    ASSERT_TRUE(connection->RunScript("BEGIN").IsOk());
    ASSERT_TRUE(connection->ExecuteBatch("INSERT INTO t VALUES (?, ?)", Rows({6, 7})).IsOk());
    EXPECT_TRUE(connection->InTransaction());
    ASSERT_TRUE(connection->RunScript("ROLLBACK").IsOk());
    EXPECT_EQ(CountOf(*connection, "t"), 3);
}

TEST_F(ServerTest, ABatchTooBigForOneMessageIsStillAllOrNothing)
{
    // Messages of about 1 KiB here (16 MiB by default): 24 rows of 200 bytes take five.
    std::unique_ptr<Connection> connection =
        Login("ada", "hunter2", std::nullopt, RemoteOptions{1024}).Value();
    ASSERT_TRUE(connection->RunScript("CREATE TABLE big (id BIGINT PRIMARY KEY, v TEXT)").IsOk());
    std::vector<std::vector<Value>> rows;
    for (std::int64_t key = 1; key <= 24; ++key)
    {
        rows.push_back({Value::BigInt(key), Value::Text(std::string(200, 'x'))});
    }
    rows.back()[0] = Value::BigInt(1); // the last row repeats the first key
    EXPECT_EQ(connection->ExecuteBatch("INSERT INTO big VALUES (?, ?)", rows).GetStatus().Code(),
              ErrorCode::kConstraintViolation);
    EXPECT_EQ(CountOf(*connection, "big"), 0);
    EXPECT_FALSE(connection->InTransaction());
    rows.back()[0] = Value::BigInt(24);
    const Result<StatementResult> inserted =
        connection->ExecuteBatch("INSERT INTO big VALUES (?, ?)", rows);
    ASSERT_TRUE(inserted.IsOk()) << inserted.GetStatus();
    EXPECT_EQ(inserted->changed, 24u);
    EXPECT_EQ(CountOf(*connection, "big"), 24);
}

TEST_F(ServerTest, AgainstAServerFromBefore22ABatchRunsAStatementPerRowAllOrNothing)
{
    Restart({}, /*features=*/0);
    std::unique_ptr<Connection> connection = Login("ada", "hunter2").Value();
    ASSERT_TRUE(connection->RunScript("CREATE TABLE t (id BIGINT PRIMARY KEY, v TEXT)").IsOk());
    const Result<StatementResult> inserted =
        connection->ExecuteBatch("INSERT INTO t VALUES (?, ?)", Rows({1, 2, 3}));
    ASSERT_TRUE(inserted.IsOk()) << inserted.GetStatus();
    EXPECT_EQ(inserted->changed, 3u);
    EXPECT_EQ(
        connection->ExecuteBatch("INSERT INTO t VALUES (?, ?)", Rows({4, 1})).GetStatus().Code(),
        ErrorCode::kConstraintViolation);
    EXPECT_EQ(CountOf(*connection, "t"), 3);
}

// The database as the test sees it: a connection in this process, which shares the server's
// store (its log's syncs included).
PageStore &StoreOf(Database &database)
{
    return *database.GetPager().Store();
}

TEST_F(ServerTest, ACommitIsOnTheDiskBeforeItsAnswerArrives)
{
    std::unique_ptr<Connection> connection = Login("ada", "hunter2").Value();
    ASSERT_TRUE(connection->RunScript("CREATE TABLE t (id BIGINT PRIMARY KEY, v TEXT)").IsOk());
    std::unique_ptr<Database> local = Database::OpenPath(path_).Value();
    const std::uint64_t before = StoreOf(*local).LogSyncs();
    for (std::int64_t key = 1; key <= 20; ++key)
    {
        const std::vector<Value> row = {Value::BigInt(key), Value::Text("x")};
        ASSERT_TRUE(connection->Execute("INSERT INTO t VALUES (?, ?)", row).IsOk());
        EXPECT_FALSE(StoreOf(*local).HasUnsyncedCommits()) << "after commit " << key;
    }
    // One client: nothing to group, so a sync per commit.
    EXPECT_EQ(StoreOf(*local).LogSyncs() - before, 20u);
}

TEST_F(ServerTest, CommitsFromManyClientsAtOnceAllLandWithoutMoreSyncsThanCommits)
{
    constexpr std::size_t kClients = 8;
    constexpr std::int64_t kCommits = 25;
    {
        std::unique_ptr<Connection> setup = Login("ada", "hunter2").Value();
        ASSERT_TRUE(setup->RunScript("CREATE TABLE t (id BIGINT PRIMARY KEY, v TEXT)").IsOk());
    }
    std::vector<std::unique_ptr<Connection>> clients;
    for (std::size_t i = 0; i < kClients; ++i)
    {
        clients.push_back(Login("ada", "hunter2").Value());
    }
    std::unique_ptr<Database> local = Database::OpenPath(path_).Value();
    const std::uint64_t before = StoreOf(*local).LogSyncs();
    std::vector<std::thread> threads;
    std::vector<int> failures(kClients, 0);
    for (std::size_t i = 0; i < kClients; ++i)
    {
        threads.emplace_back(
            [&, i]
            {
                for (std::int64_t j = 0; j < kCommits; ++j)
                {
                    const std::vector<Value> row = {
                        Value::BigInt(static_cast<std::int64_t>(i) * kCommits + j),
                        Value::Text("x")};
                    failures[i] +=
                        clients[i]->Execute("INSERT INTO t VALUES (?, ?)", row).IsOk() ? 0 : 1;
                }
            });
    }
    for (std::thread &thread : threads)
    {
        thread.join();
    }
    EXPECT_EQ(failures, std::vector<int>(kClients, 0));
    EXPECT_EQ(CountOf(*clients[0], "t"), static_cast<std::int64_t>(kClients) * kCommits);
    // Commits made while a sync is on its way share the next one; how many that is depends on
    // how long the disk takes (in a file system in memory, none: each sync ends at once). So only
    // this much is sure here; PagerTest.CommitsGoOnWhileTheLogSyncsAndTheNextSyncCoversThem shows
    // the sharing itself.
    const std::uint64_t syncs = StoreOf(*local).LogSyncs() - before;
    EXPECT_LE(syncs, kClients * static_cast<std::uint64_t>(kCommits));
    RecordProperty("syncs", std::to_string(syncs));
}

TEST_F(ServerTest, AnAnswerWaitsForTheSyncOfWhatItToldOfWhileOtherRequestsRun)
{
    // A database whose log syncs only when the test lets them.
    auto wal = std::make_shared<test::HeldSyncFile>();
    DatabaseOptions database_options;
    database_options.password_iterations = 1000;
    std::unique_ptr<Database> database =
        Database::Create(std::make_unique<MemoryFile>(std::make_shared<MemoryFile::Bytes>()),
                         std::make_unique<test::SharedFile>(wal), database_options)
            .Value();
    ASSERT_TRUE(
        database->CreateUser({"ada", MakeScramCredentials("hunter2", 1000).Value(), true}).IsOk());
    ASSERT_TRUE(database->Flush().IsOk());
    const std::shared_ptr<PageStore> store = database->GetPager().Store();
    Server::Options options;
    options.port = 0;
    server_ = Server::Start(std::move(database), options).Value();
    std::unique_ptr<Connection> first = Login("ada", "hunter2").Value();
    std::unique_ptr<Connection> second = Login("ada", "hunter2").Value();
    ASSERT_TRUE(first->RunScript("CREATE TABLE t (id BIGINT PRIMARY KEY)").IsOk());

    wal->Hold();
    std::atomic<bool> first_answered = false;
    std::thread first_insert(
        [&]
        {
            EXPECT_TRUE(first->Execute("INSERT INTO t VALUES (1)", {}).IsOk());
            first_answered = true;
        });
    wal->WaitForASync();
    // While the first commit's sync is on its way, the second connection's insert runs...
    const std::uint64_t before = store->Latest();
    std::atomic<bool> second_answered = false;
    std::thread second_insert(
        [&]
        {
            EXPECT_TRUE(second->Execute("INSERT INTO t VALUES (2)", {}).IsOk());
            second_answered = true;
        });
    const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (store->Latest() == before && std::chrono::steady_clock::now() < give_up)
    {
        std::this_thread::sleep_for(milliseconds(1));
    }
    EXPECT_GT(store->Latest(), before) << "the second insert waited for the sync";
    // ... but neither answer leaves: each tells of a commit that isn't on the disk yet.
    std::this_thread::sleep_for(milliseconds(50));
    EXPECT_FALSE(first_answered);
    EXPECT_FALSE(second_answered);
    wal->Release();
    first_insert.join();
    second_insert.join();
    EXPECT_FALSE(store->HasUnsyncedCommits());
    EXPECT_EQ(CountOf(*first, "t"), 2);
}

TEST_F(ServerTest, AStatementPastTheServersTimeLimitFailsAndTheConnectionGoesOn)
{
    ServerLimits limits;
    limits.statement_timeout = milliseconds(50);
    Restart(limits);
    std::unique_ptr<Connection> connection = Login("ada", "hunter2").Value();
    const Status stopped = connection->RunScript("WHILE TRUE DO END WHILE").GetStatus();
    EXPECT_EQ(stopped.Code(), ErrorCode::kInterrupted);
    EXPECT_EQ(stopped.Message(), "the statement ran longer than its time limit of 50 ms; make it "
                                 "do less, or raise the limit (statement_timeout)");
    EXPECT_EQ(CountOf(*connection, "(SELECT 1 UNION ALL SELECT 2) AS two"), 2);
    // The server's limit is the server's: a client can't change it, or stop a statement itself.
    EXPECT_EQ(connection->SetStatementTimeout(milliseconds(0)).Code(), ErrorCode::kNotSupported);
    EXPECT_EQ(connection->Interrupt().Code(), ErrorCode::kNotSupported);
}

// ----- Out of order -------------------------------------------------------------------------

TEST_F(ServerTest, ABatchBeforeLoginClosesTheConnection)
{
    SecureStream stream = Handshaken();
    MessageWriter batch;
    batch.Bytes("INSERT INTO t VALUES (?)");
    batch.U32(0);
    ASSERT_TRUE(stream.Write(MessageType::kBatch, batch).IsOk());
    EXPECT_FALSE(stream.Read().IsOk());
}

TEST_F(ServerTest, StatementsBeforeLoginCloseTheConnection)
{
    SecureStream stream = Handshaken();
    MessageWriter query;
    query.Bytes("SELECT 1");
    query.U32(0);
    ASSERT_TRUE(stream.Write(MessageType::kExecute, query).IsOk());
    EXPECT_EQ(stream.Read().GetStatus().Message(), "the connection was closed");
}

TEST_F(ServerTest, AnythingButAHandshakeFirstClosesTheConnection)
{
    Socket socket = Raw();
    MessageWriter query;
    query.Bytes("SELECT 1");
    ASSERT_TRUE(WriteMessage(socket, MessageType::kScript, query).IsOk());
    EXPECT_EQ(ClosedMessage(socket), "the connection was closed");
}

TEST_F(ServerTest, AnotherProtocolVersionIsRefused)
{
    Socket socket = Raw();
    MessageWriter handshake;
    handshake.U32(kProtocolVersion + 1);
    handshake.Bytes(std::string(32, '\x09'));
    ASSERT_TRUE(WriteMessage(socket, MessageType::kHandshake, handshake).IsOk());
    Result<Message> reply = ReadMessage(socket);
    ASSERT_TRUE(reply.IsOk());
    ASSERT_EQ(reply->type, MessageType::kError);
    EXPECT_EQ(ReadError(reply->reader).Message(),
              "the client speaks protocol 3, and this server speaks 2");
}

// Protocol 1 had no encryption: its clients start with Hello in the clear.
TEST_F(ServerTest, AProtocolOneClientIsToldWhichVersionTheServerSpeaks)
{
    Socket socket = Raw();
    MessageWriter hello;
    hello.U32(1);
    hello.Bytes("ada");
    hello.Bytes("nonce");
    ASSERT_TRUE(WriteMessage(socket, MessageType::kHello, hello).IsOk());
    Result<Message> reply = ReadMessage(socket);
    ASSERT_TRUE(reply.IsOk());
    ASSERT_EQ(reply->type, MessageType::kError);
    EXPECT_EQ(ReadError(reply->reader).Message(),
              "the client speaks protocol 1, and this server speaks 2");
}

// ----- Limits -------------------------------------------------------------------------------

// Before logging in, a message may be 64 KiB at most. The server closes the connection as soon as
// a header announces more, without waiting for (or allocating) the rest.
TEST_F(ServerTest, ALargeMessageBeforeLoggingInClosesTheConnectionAtOnce)
{
    Socket socket = Raw();
    const std::vector<std::uint8_t> header = {7, 0x00, 0x00, 0x10, 0x00}; // a 1 MiB handshake
    ASSERT_TRUE(socket.SendAll(header).IsOk());
    EXPECT_EQ(ClosedMessage(socket), "the connection was closed");

    SecureStream stream = Handshaken();
    MessageWriter hello;
    hello.Bytes(std::string(70'000, 'a')); // a 70 000-byte user name
    hello.Bytes("nonce");
    ASSERT_TRUE(stream.Write(MessageType::kHello, hello).IsOk());
    EXPECT_EQ(stream.Read().GetStatus().Message(), "the connection was closed");
}

// The server never waits for one client: one that stops in the middle of a message holds up
// nobody else.
TEST_F(ServerTest, AStalledClientDoesntHoldUpOthers)
{
    Socket stalled = Raw();
    ASSERT_TRUE(stalled.SendAll(std::vector<std::uint8_t>{7, 40, 0}).IsOk()); // half a header
    const auto start = std::chrono::steady_clock::now();
    std::unique_ptr<Connection> connection = Login("ada", "hunter2").Value();
    EXPECT_TRUE(connection->Execute("SELECT 1", {}).IsOk());
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(10));
}

TEST_F(ServerTest, AConnectionThatDoesntLogInInTimeIsClosed)
{
    ServerLimits limits;
    limits.login_timeout = milliseconds(200);
    Restart(limits);
    Socket idle = Raw();
    EXPECT_EQ(ClosedMessage(idle), "the connection was closed");
    SecureStream halfway = Handshaken(); // a handshake isn't a login
    EXPECT_EQ(halfway.Read().GetStatus().Message(), "the connection was closed");
    // A logged-in connection may stay quiet as long as it likes. (With a timeout a login meets
    // even under a sanitizer on a busy machine: 200 ms didn't always leave time for SCRAM.)
    limits.login_timeout = milliseconds(1500);
    Restart(limits);
    std::unique_ptr<Connection> connection = Login("ada", "hunter2").Value();
    std::this_thread::sleep_for(milliseconds(2000));
    EXPECT_TRUE(connection->Execute("SELECT 1", {}).IsOk());
}

TEST_F(ServerTest, ConnectionsOverTheLimitAreRefused)
{
    ServerLimits limits;
    limits.max_connections = 2;
    Restart(limits);
    std::unique_ptr<Connection> first = Login("ada", "hunter2").Value();
    std::unique_ptr<Connection> second = Login("ada", "hunter2").Value();
    const Status status = Login("ada", "hunter2").GetStatus();
    EXPECT_EQ(status.Code(), ErrorCode::kResourceExhausted);
    EXPECT_EQ(status.Message(),
              "the server has as many connections as it takes (2); try again later");
    first.reset();
    // The server sees the first one go when it reads its goodbye.
    Result<std::unique_ptr<Connection>> third = Status(ErrorCode::kInternal, "not tried");
    for (int attempt = 0; attempt < 50 && !third.IsOk(); ++attempt)
    {
        std::this_thread::sleep_for(milliseconds(20));
        third = Login("ada", "hunter2");
    }
    EXPECT_TRUE(third.IsOk()) << third.GetStatus();
}

// Only connections still logging in count: logged-in ones from the same address don't.
TEST_F(ServerTest, TooManyLoginsAtOnceFromOneAddressAreRefused)
{
    ServerLimits limits;
    limits.max_logging_in_per_address = 1;
    Restart(limits);
    std::unique_ptr<Connection> first = Login("ada", "hunter2").Value();
    std::unique_ptr<Connection> second = Login("ada", "hunter2").Value();
    Socket logging_in = Raw();
    ASSERT_TRUE(logging_in.SendAll(std::vector<std::uint8_t>{7}).IsOk());
    std::this_thread::sleep_for(milliseconds(100)); // let the server take it
    const Status status = Login("ada", "hunter2").GetStatus();
    EXPECT_EQ(status.Code(), ErrorCode::kResourceExhausted);
    EXPECT_EQ(status.Message(),
              "too many connections from 127.0.0.1 are logging in at once; try again later");
}

TEST_F(ServerTest, RepeatedFailedLoginsAreAnsweredMoreSlowly)
{
    ServerLimits limits;
    limits.free_failures = 1;
    limits.failure_delay = milliseconds(300);
    Restart(limits);
    const auto failing_login = [&]
    {
        const auto start = std::chrono::steady_clock::now();
        EXPECT_EQ(Login("ada", "wrong").GetStatus().Message(),
                  "the user name or password is wrong");
        return std::chrono::steady_clock::now() - start;
    };
    static_cast<void>(failing_login()); // free
    EXPECT_GE(failing_login(), milliseconds(300));
    EXPECT_GE(failing_login(), milliseconds(600));
    // The right password isn't held up.
    EXPECT_TRUE(Login("ada", "hunter2").IsOk());
}

TEST(ServerOptionsTest, AServerListensOnThisMachineOnlyUnlessToldOtherwise)
{
    EXPECT_EQ(Server::Options{}.address, "127.0.0.1");
}

// ----- The delays themselves ----------------------------------------------------------------

TEST(LoginThrottleTest, TheFirstFailuresAreFreeThenTheDelayDoublesUpToTheLimit)
{
    ServerLimits limits; // 3 free, then 1 s doubling up to 30 s
    LoginThrottle throttle;
    const ServerClock::time_point now{};
    std::vector<long long> delays;
    for (int i = 0; i < 10; ++i)
    {
        delays.push_back(throttle.Failed("10.0.0.1", now, limits).count());
    }
    EXPECT_EQ(delays,
              (std::vector<long long>{0, 0, 0, 1000, 2000, 4000, 8000, 16000, 30000, 30000}));
}

TEST(LoginThrottleTest, EachAddressCountsApart)
{
    ServerLimits limits;
    limits.free_failures = 0;
    LoginThrottle throttle;
    const ServerClock::time_point now{};
    EXPECT_EQ(throttle.Failed("10.0.0.1", now, limits), milliseconds(1000));
    EXPECT_EQ(throttle.Failed("10.0.0.1", now, limits), milliseconds(2000));
    EXPECT_EQ(throttle.Failed("10.0.0.2", now, limits), milliseconds(1000));
}

TEST(LoginThrottleTest, FailuresAreForgottenAfterAQuietSpell)
{
    ServerLimits limits;
    limits.free_failures = 0;
    LoginThrottle throttle;
    const ServerClock::time_point start{};
    EXPECT_EQ(throttle.Failed("10.0.0.1", start, limits), milliseconds(1000));
    EXPECT_EQ(throttle.Failed("10.0.0.1", start + std::chrono::minutes(14), limits),
              milliseconds(2000));
    EXPECT_EQ(throttle.Failed("10.0.0.1", start + std::chrono::minutes(30), limits),
              milliseconds(1000));
}

} // namespace
} // namespace mapsql
