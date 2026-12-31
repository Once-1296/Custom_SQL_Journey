// Stopping a statement (Database::CheckRunning): a time limit, and an interrupt from another
// thread (mapsql_interrupt). A statement meets either within a batch of rows or a step of a
// script, fails with kInterrupted, and changes nothing; the next statement starts afresh.

#include "catalog/database.h"
#include "engine/session.h"

#include <gtest/gtest.h>

#include <chrono>
#include <memory>
#include <string>
#include <thread>

namespace mapsql
{
namespace
{

using std::chrono::milliseconds;

// The rows of a statement's last result, "1; 2", or "error CODE: message".
std::string Answer(Session &session, const std::string &sql)
{
    const Result<std::vector<StatementResult>> results = session.Run(sql);
    if (!results.IsOk())
    {
        return "error " + std::string(ErrorCodeName(results.GetStatus().Code())) + ": " +
               results.GetStatus().Message();
    }
    std::string text;
    for (const std::vector<Value> &row : results->back().rows)
    {
        text += (text.empty() ? "" : "; ") + row[0].ToString();
    }
    return text;
}

// A table of 400 rows: its four-way cross join has 25.6 billion rows, far more than any limit
// here allows (a release build counts the three-way join's 64 million in under a second).
class StatementLimitTest : public testing::Test
{
protected:
    void SetUp() override
    {
        database_ = Database::InMemory().Value();
        session_ = std::make_unique<Session>(*database_);
        ASSERT_EQ(Run("CREATE TABLE t (n BIGINT); FOR i IN 1 TO 400 DO INSERT INTO t VALUES (i); "
                      "END FOR"),
                  "");
    }

    std::string Run(const std::string &sql) { return Answer(*session_, sql); }

    static constexpr const char *kLong = "SELECT count(*) FROM t a, t b, t c, t d";
    std::unique_ptr<Database> database_;
    std::unique_ptr<Session> session_;
};

TEST_F(StatementLimitTest, AStatementPastItsTimeLimitFailsAndTheNextStartsAfresh)
{
    database_->SetStatementTimeout(milliseconds(50));
    const auto start = std::chrono::steady_clock::now();
    EXPECT_EQ(Run(kLong), "error Interrupted: the statement ran longer than its time limit of 50 "
                          "ms; make it do less, or raise the limit (statement_timeout)");
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(2));
    EXPECT_EQ(Run("SELECT count(*) FROM t"), "400");
    database_->SetStatementTimeout(milliseconds(1000));
    EXPECT_EQ(Run("SELECT count(*) FROM t a, t b"), "160000");
    EXPECT_EQ(Run(kLong),
              "error Interrupted: the statement ran longer than its time limit of 1 s; make it do "
              "less, or raise the limit (statement_timeout)");
}

// A filter that keeps no row hands nothing up from the scan: the scan itself asks at each row
// group.
TEST_F(StatementLimitTest, AScanThatFindsNothingStopsToo)
{
    ASSERT_EQ(Run("CREATE TABLE many (n BIGINT); INSERT INTO many SELECT a.n * 1000 + b.n FROM t "
                  "a, t b"),
              "");
    database_->SetStatementTimeout(milliseconds(1));
    EXPECT_EQ(Run("SELECT count(*) FROM many WHERE n * n % 1000003 = -1"),
              "error Interrupted: the statement ran longer than its time limit of 1 ms; make it "
              "do less, or raise the limit (statement_timeout)");
    database_->SetStatementTimeout(milliseconds(0));
    EXPECT_EQ(Run("SELECT count(*) FROM many WHERE n * n % 1000003 = -1"), "0");
}

TEST_F(StatementLimitTest, AScriptPastItsTimeLimitStopsInAnyLoop)
{
    database_->SetStatementTimeout(milliseconds(30));
    const std::string stopped = "error Interrupted: the statement ran longer than its time limit "
                                "of 30 ms; make it do less, or raise the limit (statement_timeout)";
    EXPECT_EQ(Run("LET i = 0; WHILE TRUE DO SET i = i + 1; END WHILE"), stopped);
    EXPECT_EQ(Run("WHILE TRUE DO END WHILE"), stopped);
    EXPECT_EQ(Run("FOR i IN 1 TO 9223372036854775807 DO END FOR"), stopped);
    EXPECT_EQ(Run("SELECT 1"), "1");
}

TEST_F(StatementLimitTest, AnInterruptStopsTheStatementRunning)
{
    std::thread stopper(
        [&]
        {
            std::this_thread::sleep_for(milliseconds(30));
            database_->Interrupt();
        });
    EXPECT_EQ(Run(kLong), "error Interrupted: the statement was interrupted");
    stopper.join();
    // One made while nothing runs is forgotten: the next statement runs to its end.
    database_->Interrupt();
    EXPECT_EQ(Run("SELECT count(*) FROM t a, t b"), "160000");
}

TEST_F(StatementLimitTest, AStoppedStatementChangesNothing)
{
    database_->SetStatementTimeout(milliseconds(50));
    const std::string stopped = "error Interrupted: the statement ran longer than its time limit "
                                "of 50 ms; make it do less, or raise the limit (statement_timeout)";
    EXPECT_EQ(Run("INSERT INTO t SELECT a.n FROM t a, t b, t c"), stopped);
    EXPECT_EQ(Run("SELECT count(*) FROM t"), "400");
    // In a transaction, the statement is undone and the transaction goes on.
    EXPECT_EQ(Run("BEGIN; INSERT INTO t VALUES (1000)"), "");
    EXPECT_EQ(Run("UPDATE t SET n = n + 1 WHERE n IN (SELECT a.n FROM t a, t b, t c)"), stopped);
    EXPECT_EQ(Run("COMMIT; SELECT count(*), sum(n) FROM t"), "401");
    EXPECT_EQ(Run("SELECT sum(n) FROM t"), "81200");
}

// A scan that worker threads share stops too: each worker asks before each chunk of row groups.
TEST(StatementLimitParallelTest, AParallelScanStops)
{
    DatabaseOptions options;
    options.threads = 4;
    std::unique_ptr<Database> database = Database::InMemory(options).Value();
    Session session(*database);
    ASSERT_EQ(Answer(session, "CREATE TABLE big (k BIGINT, n BIGINT) WITH LAYOUT '{\"layout\": "
                              "\"column\", \"row_group_size\": 64}'; "
                              "FOR i IN 1 TO 4096 DO INSERT INTO big VALUES (i % 2, i); END FOR"),
              "");
    database->SetStatementTimeout(milliseconds(1));
    // 4,096 rows joined on two keys: 8 million rows to count.
    EXPECT_EQ(Answer(session, "SELECT count(*) FROM big a JOIN big b ON a.k = b.k"),
              "error Interrupted: the statement ran longer than its time limit of 1 ms; make it "
              "do less, or raise the limit (statement_timeout)");
    database->SetStatementTimeout(milliseconds(0));
    EXPECT_EQ(Answer(session, "SELECT count(*) FROM big a JOIN big b ON a.k = b.k"), "8388608");
    // A parallel scan that finds nothing: each worker asks before each chunk.
    ASSERT_EQ(Answer(session, "CREATE TABLE cols (k BIGINT, n BIGINT) USING COLUMN; INSERT INTO "
                              "cols SELECT a.n, b.n FROM big a, big b WHERE b.n <= 160"),
              "");
    database->SetStatementTimeout(milliseconds(1));
    EXPECT_EQ(Answer(session, "SELECT count(*) FROM cols WHERE k * n % 1000003 = -1"),
              "error Interrupted: the statement ran longer than its time limit of 1 ms; make it "
              "do less, or raise the limit (statement_timeout)");
}

} // namespace
} // namespace mapsql
