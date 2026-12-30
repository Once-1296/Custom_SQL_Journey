#include "engine/session.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <random>

namespace mapsql
{
namespace
{

// Rows as the shell shows their values.
std::vector<std::vector<std::string>> Texts(const std::vector<std::vector<Value>> &rows)
{
    std::vector<std::vector<std::string>> texts;
    for (const std::vector<Value> &row : rows)
    {
        std::vector<std::string> cells;
        for (const Value &value : row)
        {
            cells.push_back(value.ToString());
        }
        texts.push_back(std::move(cells));
    }
    return texts;
}

class SessionTest : public testing::Test
{
protected:
    void SetUp() override
    {
        database_ = Database::InMemory().Value();
        session_ = std::make_unique<Session>(*database_);
    }

    // Runs `sql`, expecting success, and returns the last statement's result.
    StatementResult MustRun(std::string_view sql)
    {
        Result<std::vector<StatementResult>> results = session_->Run(sql);
        EXPECT_TRUE(results.IsOk()) << sql << ": " << results.GetStatus();
        return results.IsOk() && !results->empty() ? results->back() : StatementResult{};
    }

    Status RunStatus(std::string_view sql) { return session_->Run(sql).GetStatus(); }

    std::unique_ptr<Database> database_;
    std::unique_ptr<Session> session_;
};

TEST_F(SessionTest, CreateTableRecordsColumnsAndLayout)
{
    EXPECT_EQ(MustRun("CREATE TABLE orders (id BIGINT NOT NULL, status TEXT DEFAULT 'new', "
                      "amount NUMERIC(10, 2) NULL) USING COLUMN")
                  .text,
              "CREATE TABLE");
    const Table *orders = database_->FindTable("orders");
    ASSERT_NE(orders, nullptr);
    EXPECT_EQ(
        orders->Columns(),
        (std::vector<ColumnSchema>{{"id", LogicalType::BigInt(), true, std::nullopt},
                                   {"status", LogicalType::Text(), false, "'new'"},
                                   {"amount", LogicalType::Decimal(10, 2), false, std::nullopt}}));
    EXPECT_EQ(orders->GetLayout().kind, LayoutKind::kColumn);
}

TEST_F(SessionTest, ShowListsTablesColumnsAndLayouts)
{
    MustRun("CREATE TABLE b (x INT) USING PAX; CREATE TABLE a (y TEXT NOT NULL DEFAULT 'z')");
    const StatementResult tables = MustRun("SHOW TABLES");
    EXPECT_EQ(tables.columns, (std::vector<std::string>{"name", "layout", "rows"}));
    EXPECT_EQ(Texts(tables.rows),
              (std::vector<std::vector<std::string>>{{"a", "row", "0"}, {"b", "pax", "0"}}));
    const StatementResult columns = MustRun("SHOW COLUMNS FROM a");
    EXPECT_EQ(Texts(columns.rows),
              (std::vector<std::vector<std::string>>{{"y", "TEXT", "no", "'z'"}}));
    EXPECT_EQ(MustRun("SHOW LAYOUT b").text,
              "{\n  \"layout\": \"pax\",\n  \"row_group_size\": 2048\n}");
}

TEST_F(SessionTest, InlineLayoutJson)
{
    MustRun(R"(CREATE TABLE events (id BIGINT, kind TEXT, payload TEXT)
               WITH LAYOUT '{"layout": "hybrid", "groups": [{"columns": ["id", "kind"]}, {"columns": ["payload"], "format": "column"}]}')");
    const Layout &layout = database_->FindTable("events")->GetLayout();
    ASSERT_EQ(layout.groups.size(), 2u);
    EXPECT_EQ(layout.groups[1], (ColumnGroup{{2}, GroupFormat::kColumn}));
}

TEST_F(SessionTest, LayoutFiles)
{
    const std::string path = (std::filesystem::temp_directory_path() /
                              ("mapsql_layout_" + std::to_string(std::random_device{}()) + ".json"))
                                 .string();
    {
        std::ofstream file(path);
        file << "{\"layout\": \"column\", \"encodings\": {\"kind\": \"dict\"}}\n";
    }
    MustRun("CREATE TABLE t (id BIGINT, kind TEXT) WITH LAYOUT '" + path + "'");
    {
        std::ofstream file(path);
        file << "{\"layout\": \"columns\"}";
    }
    const Status bad = RunStatus("CREATE TABLE u (id BIGINT) WITH LAYOUT '" + path + "'");
    std::filesystem::remove(path);
    EXPECT_EQ(database_->FindTable("t")->GetLayout().encodings[1], Encoding::kDict);
    EXPECT_EQ(bad.Message(), path + ": invalid layout: layout: \"columns\" is not a layout; use "
                                    "\"row\", \"column\", \"pax\" or \"hybrid\"");
    EXPECT_EQ(RunStatus("CREATE TABLE v (id BIGINT) WITH LAYOUT '" + path + "'").Code(),
              ErrorCode::kNotFound);
}

TEST_F(SessionTest, ShowLayoutFeedsBackIntoSetLayout)
{
    MustRun(R"(CREATE TABLE t (a INT, b TEXT, c BOOLEAN)
               WITH LAYOUT '{"layout": "hybrid", "row_group_size": 10, "groups": [{"columns": ["c", "a"], "format": "column"}, {"columns": ["b"]}], "encodings": {"a": "dict"}}')");
    const Layout before = database_->FindTable("t")->GetLayout();
    const std::string shown = MustRun("SHOW LAYOUT t").text;
    MustRun("ALTER TABLE t SET LAYOUT USING ROW");
    EXPECT_EQ(database_->FindTable("t")->GetLayout().kind, LayoutKind::kRow);
    std::string quoted;
    for (const char c : shown)
    {
        quoted += c == '\'' ? std::string("''") : std::string(1, c);
    }
    MustRun("ALTER TABLE t SET LAYOUT '" + quoted + "'");
    EXPECT_EQ(database_->FindTable("t")->GetLayout(), before);
}

TEST_F(SessionTest, AlterTableKeepsTheRows)
{
    MustRun("CREATE TABLE t (a INT, b TEXT)");
    Table *table = database_->FindTable("t");
    for (std::int32_t i = 0; i < 50; ++i)
    {
        ASSERT_TRUE(
            table->Insert(std::vector<Value>{Value::Integer(i), Value::Text(std::to_string(i))})
                .IsOk());
    }
    MustRun("ALTER TABLE t SET LAYOUT USING COLUMN");
    EXPECT_EQ(table->RowCount(), 50u);
    EXPECT_EQ(Texts(MustRun("SHOW TABLES").rows)[0],
              (std::vector<std::string>{"t", "column", "50"}));
}

TEST_F(SessionTest, IfNotExistsAndIfExists)
{
    MustRun("CREATE TABLE t (a INT)");
    EXPECT_EQ(MustRun("CREATE TABLE IF NOT EXISTS t (b TEXT)").text,
              "the table t already exists; nothing to do");
    EXPECT_EQ(RunStatus("CREATE TABLE t (b TEXT)").Code(), ErrorCode::kAlreadyExists);
    EXPECT_EQ(RunStatus("DROP TABLE t, missing").Message(), "there is no table missing");
    EXPECT_NE(database_->FindTable("t"), nullptr); // nothing was dropped
    MustRun("DROP TABLE IF EXISTS t, missing");
    EXPECT_EQ(database_->FindTable("t"), nullptr);
}

TEST_F(SessionTest, MistakesInDefinitions)
{
    EXPECT_EQ(RunStatus("CREATE TABLE t (a STRING)").Message(), "unknown type STRING");
    EXPECT_EQ(RunStatus("CREATE TABLE t (a DECIMAL(39))").Message(),
              "DECIMAL precision must be from 1 to 38 (18 for a column), not 39");
    EXPECT_EQ(RunStatus("CREATE TABLE t (a DECIMAL(20))").Message(),
              "a DECIMAL column holds at most 18 digits, not 20; DECIMALs of up to 38 digits are "
              "for values a query computes");
    EXPECT_EQ(RunStatus("CREATE TABLE t (a DECIMAL(10)); ALTER TABLE t ALTER COLUMN a TYPE "
                        "DECIMAL(30, 2)")
                  .Message(),
              "a DECIMAL column holds at most 18 digits, not 30; DECIMALs of up to 38 digits are "
              "for values a query computes");
    EXPECT_EQ(RunStatus("CREATE TABLE t (a INT NULL NOT NULL)").Message(),
              "the column a can't be both NULL and NOT NULL");
    EXPECT_EQ(RunStatus("CREATE TABLE t (a INT) USING COLUMNS").Code(), ErrorCode::kNotFound);
    EXPECT_EQ(RunStatus("CREATE TABLE s.t (a INT)").Message(),
              "qualified names such as s.t aren't supported yet; MapSQL has no schemas");
    EXPECT_EQ(RunStatus("ALTER TABLE missing SET LAYOUT USING ROW").Code(), ErrorCode::kNotFound);
    EXPECT_EQ(RunStatus("SHOW COLUMNS FROM missing").Message(), "there is no table missing");
}

TEST_F(SessionTest, SyntaxErrorsComeWithTheirPosition)
{
    const Status status = RunStatus("SHOW TABLES;\nCREATE TABLE (a INT)");
    EXPECT_EQ(status.Code(), ErrorCode::kSyntaxError);
    EXPECT_EQ(status.Message(), "2:14: expected a name, found `(`");
}

TEST_F(SessionTest, TheRunStopsAtTheFirstError)
{
    EXPECT_EQ(
        RunStatus("CREATE TABLE a (x INT); SELECT y FROM a; CREATE TABLE b (x INT)").Message(),
        "there is no column y");
    EXPECT_NE(database_->FindTable("a"), nullptr);
    EXPECT_EQ(database_->FindTable("b"), nullptr);
}

// A changed password gets the database's current rounds; other users keep theirs until then.
TEST(SessionUsersTest, AChangedPasswordMovesToTheCurrentIterations)
{
    DatabaseOptions options;
    options.password_iterations = 1000;
    std::unique_ptr<Database> database = Database::InMemory(options).Value();
    Session session(*database);
    ASSERT_TRUE(
        session.Run("CREATE USER ada WITH PASSWORD 'a'; CREATE USER bob WITH PASSWORD 'b'").IsOk());
    ASSERT_TRUE(database->SetPasswordIterations(2000).IsOk());
    ASSERT_TRUE(session.Run("ALTER USER ada WITH PASSWORD 'a2'").IsOk());
    EXPECT_EQ(database->FindUser("ada")->credentials->iterations, 2000u);
    EXPECT_EQ(database->FindUser("bob")->credentials->iterations, 1000u);
}

// Who may manage users, as a server's sessions see it: root is a superuser, ada and bob aren't.
class SessionSuperuserTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        DatabaseOptions options;
        options.password_iterations = 1000;
        database_ = Database::InMemory(options).Value();
        Session setup(*database_); // in this process: acts as a superuser
        ASSERT_TRUE(setup
                        .Run("CREATE USER root WITH SUPERUSER PASSWORD 'r'; CREATE USER ada WITH "
                             "PASSWORD 'a'; CREATE USER bob WITH PASSWORD 'b'")
                        .IsOk());
    }

    // The outcome of `sql` run as `user`: "ok", or the error's message.
    std::string As(const std::string &user, const std::string &sql)
    {
        Session session(*database_);
        session.SetUser(user);
        const Result<std::vector<StatementResult>> result = session.Run(sql);
        return result.IsOk() ? "ok" : result.GetStatus().Message();
    }

    std::unique_ptr<Database> database_;
};

TEST_F(SessionSuperuserTest, OnlyASuperuserManagesOtherUsers)
{
    EXPECT_EQ(As("ada", "CREATE USER eve WITH PASSWORD 'e'"), "only a superuser can create users");
    EXPECT_EQ(As("ada", "CREATE USER IF NOT EXISTS bob"), "only a superuser can create users");
    EXPECT_EQ(As("ada", "DROP USER bob"), "only a superuser can drop users");
    EXPECT_EQ(As("ada", "DROP USER IF EXISTS nobody"), "only a superuser can drop users");
    EXPECT_EQ(As("ada", "ALTER USER bob WITH PASSWORD 'mine now'"),
              "only a superuser can change another user");
    // The same answer whether or not the user exists, so names can't be probed.
    EXPECT_EQ(As("ada", "ALTER USER nobody WITH PASSWORD 'x'"),
              "only a superuser can change another user");
    EXPECT_EQ(As("ada", "ALTER USER ada WITH SUPERUSER"),
              "only a superuser can make or unmake superusers");

    EXPECT_EQ(As("root", "CREATE USER eve WITH PASSWORD 'e'"), "ok");
    EXPECT_EQ(As("root", "ALTER USER bob WITH SUPERUSER"), "ok");
    EXPECT_EQ(As("bob", "DROP USER eve"), "ok"); // bob is a superuser now
    EXPECT_EQ(As("root", "ALTER USER bob WITH NOSUPERUSER"), "ok");
    EXPECT_EQ(As("bob", "CREATE USER eve"), "only a superuser can create users");
}

TEST_F(SessionSuperuserTest, AnyoneChangesTheirOwnPassword)
{
    const ScramCredentials before = *database_->FindUser("ada")->credentials;
    EXPECT_EQ(As("ada", "ALTER USER ada WITH PASSWORD 'new'"), "ok");
    EXPECT_NE(*database_->FindUser("ada")->credentials, before);
    EXPECT_FALSE(database_->FindUser("ada")->superuser);
}

TEST_F(SessionSuperuserTest, AlterUserChangesOnlyWhatItNames)
{
    const ScramCredentials password = *database_->FindUser("ada")->credentials;
    EXPECT_EQ(As("root", "ALTER USER ada WITH SUPERUSER"), "ok");
    EXPECT_TRUE(database_->FindUser("ada")->superuser);
    EXPECT_EQ(*database_->FindUser("ada")->credentials, password);
    EXPECT_EQ(As("root", "ALTER USER ada WITH PASSWORD 'other'"), "ok");
    EXPECT_TRUE(database_->FindUser("ada")->superuser);
}

// A user who is dropped, or loses the flag, while connected loses its powers at once.
TEST_F(SessionSuperuserTest, ASessionSeesItsUsersFlagAsItIsNow)
{
    Session session(*database_);
    session.SetUser("bob");
    EXPECT_FALSE(session.Run("CREATE USER eve").IsOk());
    EXPECT_EQ(As("root", "ALTER USER bob WITH SUPERUSER"), "ok");
    EXPECT_TRUE(session.Run("CREATE USER eve").IsOk());
    EXPECT_EQ(As("root", "DROP USER bob"), "ok");
    EXPECT_EQ(session.Run("DROP USER eve").GetStatus().Message(),
              "only a superuser can drop users");
}

// Procedures run with their caller's rights (statements chapter, pending review).
TEST_F(SessionSuperuserTest, AProcedureRunsWithItsCallersRights)
{
    EXPECT_EQ(As("root", "CREATE PROCEDURE add_eve() AS BEGIN CREATE USER eve; END"), "ok");
    EXPECT_EQ(As("ada", "CALL add_eve()"),
              "in the procedure add_eve: only a superuser can create users");
    EXPECT_EQ(As("root", "CALL add_eve()"), "ok");
}

TEST_F(SessionSuperuserTest, ASessionWithoutAUserActsAsASuperuser)
{
    Session embedded(*database_);
    EXPECT_TRUE(embedded.Run("CREATE USER eve WITH SUPERUSER; DROP USER bob").IsOk());
}

} // namespace
} // namespace mapsql
