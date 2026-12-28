// Part 10's "done when": the privilege matrix passes in both modes. Each row is a statement, each
// column a user, and each cell what happens when that user runs it: "ok", or the exact error.
// Every cell runs inside BEGIN ... ROLLBACK, so none changes what the next one sees, once with
// sessions in this process (Session::SetUser) and once through a server.
//
// The users:
//   owner    made the table t (a INTEGER PRIMARY KEY, b TEXT) and the view v (SELECT a FROM t)
//   reader   SELECT on t
//   writer   INSERT, UPDATE (b) and DELETE on t
//   member   belongs to the role r, which has SELECT (a) on t
//   stranger SELECT on v only
//   admin    a superuser

#include "catalog/database.h"
#include "client/connection.h"
#include "client/remote.h"
#include "common/scram.h"
#include "engine/session.h"
#ifndef MAPSQL_OMIT_NETWORK
#include "server/server.h"
#endif

#include <gtest/gtest.h>

#include <array>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

namespace mapsql
{
namespace
{

const std::array<std::string, 6> kUsers = {"owner",  "reader",   "writer",
                                           "member", "stranger", "admin"};

struct Row
{
    std::string statement;
    std::array<std::string, 6> outcomes; // in kUsers' order
};

std::string Denied(const std::string &user, const std::string &what)
{
    return user + " may not " + what;
}

// Every user but the owner and the superuser gets the same error.
std::array<std::string, 6> OwnerOnly(const std::string &what)
{
    return {"ok",
            Denied("reader", what),
            Denied("writer", what),
            Denied("member", what),
            Denied("stranger", what),
            "ok"};
}

const std::vector<Row> &Matrix()
{
    static const std::vector<Row> rows = {
        {"SELECT a FROM t",
         {"ok", "ok", Denied("writer", "SELECT from t"), "ok", Denied("stranger", "SELECT from t"),
          "ok"}},
        {"SELECT b FROM t",
         {"ok", "ok", Denied("writer", "SELECT from t"),
          Denied("member", "SELECT the column b of t"), Denied("stranger", "SELECT from t"), "ok"}},
        {"SELECT count(*) FROM t",
         {"ok", "ok", Denied("writer", "SELECT from t"), "ok", Denied("stranger", "SELECT from t"),
          "ok"}},
        {"SELECT a FROM v",
         {"ok", Denied("reader", "SELECT from v"), Denied("writer", "SELECT from v"),
          Denied("member", "SELECT from v"), "ok", "ok"}},
        {"INSERT INTO t VALUES (2, 'y')",
         {"ok", Denied("reader", "INSERT into t"), "ok", Denied("member", "INSERT into t"),
          Denied("stranger", "INSERT into t"), "ok"}},
        {"UPDATE t SET b = 'z'",
         {"ok", Denied("reader", "UPDATE t"), "ok", Denied("member", "UPDATE t"),
          Denied("stranger", "UPDATE t"), "ok"}},
        {"UPDATE t SET a = 5",
         {"ok", Denied("reader", "UPDATE t"), Denied("writer", "UPDATE the column a of t"),
          Denied("member", "UPDATE t"), Denied("stranger", "UPDATE t"), "ok"}},
        {"UPDATE t SET b = 'z' WHERE a = 1",
         {"ok", Denied("reader", "UPDATE t"), Denied("writer", "SELECT the column a of t"),
          Denied("member", "UPDATE t"), Denied("stranger", "UPDATE t"), "ok"}},
        {"DELETE FROM t",
         {"ok", Denied("reader", "DELETE from t"), "ok", Denied("member", "DELETE from t"),
          Denied("stranger", "DELETE from t"), "ok"}},
        {"TRUNCATE t", OwnerOnly("TRUNCATE t")},
        {"ALTER TABLE t ADD COLUMN c INTEGER", OwnerOnly("ALTER t")},
        {"CREATE INDEX t_b ON t (b)", OwnerOnly("ALTER t")},
        {"DROP TABLE t", OwnerOnly("DROP t")},
        {"CREATE TABLE x (y INTEGER)", OwnerOnly("CREATE in this database")},
        {"GRANT SELECT ON t TO stranger", OwnerOnly("grant SELECT on t")},
        {"CREATE ROLE z",
         {"only a superuser can create roles", "only a superuser can create roles",
          "only a superuser can create roles", "only a superuser can create roles",
          "only a superuser can create roles", "ok"}},
        {"GRANT r TO stranger",
         {"only a superuser can grant roles", "only a superuser can grant roles",
          "only a superuser can grant roles", "only a superuser can grant roles",
          "only a superuser can grant roles", "ok"}},
    };
    return rows;
}

// Runs one statement as one user: "ok" or the error's message.
using Runner = std::function<std::string(std::size_t user, const std::string &sql)>;

// The setup, then every cell.
void RunMatrix(const Runner &run)
{
    const std::size_t owner = 0;
    const std::size_t admin = 5;
    for (const std::string sql :
         {"CREATE TABLE t (a INTEGER PRIMARY KEY, b TEXT)", "INSERT INTO t VALUES (1, 'x')",
          "CREATE VIEW v AS SELECT a FROM t", "GRANT SELECT ON t TO reader",
          "GRANT INSERT, UPDATE (b), DELETE ON t TO writer", "GRANT SELECT ON v TO stranger"})
    {
        ASSERT_EQ(run(owner, sql), "ok") << sql;
    }
    for (const std::string sql :
         {"CREATE ROLE r", "GRANT SELECT (a) ON t TO r", "GRANT r TO member"})
    {
        ASSERT_EQ(run(admin, sql), "ok") << sql;
    }
    for (const Row &row : Matrix())
    {
        for (std::size_t user = 0; user < kUsers.size(); ++user)
        {
            ASSERT_EQ(run(user, "BEGIN"), "ok");
            EXPECT_EQ(run(user, row.statement), row.outcomes[user])
                << kUsers[user] << ": " << row.statement;
            ASSERT_EQ(run(user, "ROLLBACK"), "ok");
        }
    }
}

// The users, with passwords (the server needs them), owner allowed to create.
void AddUsers(Database &database)
{
    for (const std::string &user : kUsers)
    {
        ASSERT_TRUE(database
                        .CreateUser({user, MakeScramCredentials("pw-" + user, 1000).Value(),
                                     user == "admin"})
                        .IsOk());
    }
    ASSERT_TRUE(database.Grant({"owner", "", Privilege::kCreate}).IsOk());
    ASSERT_TRUE(database.Commit().IsOk());
}

TEST(PrivilegeMatrixTest, EveryUserGetsWhatTheirPrivilegesAllowInThisProcess)
{
    DatabaseOptions options;
    options.password_iterations = 1000;
    std::unique_ptr<Database> database = Database::InMemory(options).Value();
    AddUsers(*database);
    std::vector<std::unique_ptr<Database>> connections;
    std::vector<std::unique_ptr<Session>> sessions;
    for (const std::string &user : kUsers)
    {
        connections.push_back(database->Connect().Value());
        sessions.push_back(std::make_unique<Session>(*connections.back()));
        sessions.back()->SetUser(user);
    }
    RunMatrix(
        [&](std::size_t user, const std::string &sql)
        {
            const Result<std::vector<StatementResult>> results = sessions[user]->Run(sql);
            return results.IsOk() ? std::string("ok") : results.GetStatus().Message();
        });
    sessions.clear();
}

#ifndef MAPSQL_OMIT_NETWORK
TEST(PrivilegeMatrixTest, EveryUserGetsWhatTheirPrivilegesAllowThroughAServer)
{
    const std::string path = (std::filesystem::temp_directory_path() /
                              ("mapsql_matrix_test_" + std::to_string(std::random_device{}())))
                                 .string();
    DatabaseOptions options;
    options.password_iterations = 1000;
    {
        std::unique_ptr<Database> database = Database::OpenPath(path, options).Value();
        AddUsers(*database);
    }
    {
        Server::Options server_options;
        server_options.path = path;
        server_options.port = 0;
        std::unique_ptr<Server> server = Server::Start(server_options).Value();
        std::vector<std::unique_ptr<Connection>> connections;
        for (const std::string &user : kUsers)
        {
            Result<std::unique_ptr<Connection>> connection =
                OpenRemote(user, "127.0.0.1", server->Port(), "pw-" + user);
            ASSERT_TRUE(connection.IsOk()) << user << ": " << connection.GetStatus();
            connections.push_back(std::move(connection).Value());
        }
        RunMatrix(
            [&](std::size_t user, const std::string &sql)
            {
                const auto results = connections[user]->Execute(sql, {});
                return results.IsOk() ? std::string("ok") : results.GetStatus().Message();
            });
    }
    std::filesystem::remove(path);
}
#endif

} // namespace
} // namespace mapsql
