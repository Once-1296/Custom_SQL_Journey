#include "catalog/database.h"
#include "engine/session.h"
#include "support/random.h"

#include <gtest/gtest.h>

#include <cmath>
#include <random>
#include <string>

namespace mapsql
{
namespace
{

// The rows of a query's last statement, a row per line, or its error.
std::string Query(Session &session, const std::string &sql)
{
    const Result<std::vector<StatementResult>> results = session.Run(sql);
    if (!results.IsOk())
    {
        return "error: " + results.GetStatus().Message();
    }
    std::string text;
    for (const std::vector<Value> &row : results->back().rows)
    {
        for (std::size_t i = 0; i < row.size(); ++i)
        {
            text += (i > 0 ? "," : "") + row[i].ToString();
        }
        text += "\n";
    }
    return text;
}

// One database, two connections: one that scans on one thread, one that splits big scans among
// four (executor.cpp, "Parallel scans"). A table of 40 row groups of 64 rows is big enough to be
// split into chunks of 8 row groups.
class ParallelScanTest : public testing::TestWithParam<const char *>
{
protected:
    void SetUp() override
    {
        DatabaseOptions options;
        options.threads = 4;
        parallel_ = Database::InMemory(options).Value();
        DatabaseOptions one;
        one.threads = 1;
        serial_ = parallel_->Connect(one).Value();
        parallel_session_ = std::make_unique<Session>(*parallel_);
        serial_session_ = std::make_unique<Session>(*serial_);
    }

    // Runs `sql` on both connections; they must agree.
    std::string Both(const std::string &sql)
    {
        const std::string answer = Query(*parallel_session_, sql);
        EXPECT_EQ(answer, Query(*serial_session_, sql)) << sql;
        return answer;
    }

    void Load(const std::string &table, std::uint64_t seed)
    {
        const std::string layout = std::string(GetParam()) == "row" ? "row" : "column";
        ASSERT_EQ(Query(*parallel_session_,
                        "CREATE TABLE " + table +
                            " (id BIGINT, g TEXT, n BIGINT, d DOUBLE, m DECIMAL(10, 2)) WITH LAYOUT"
                            " '{\"layout\": \"" +
                            layout + "\", \"row_group_size\": 64}'"),
                  "");
        std::mt19937_64 rng(seed);
        std::string insert = "BEGIN;";
        for (int i = 0; i < 64 * 40; ++i)
        {
            const auto maybe = [&](const std::string &value)
            { return rng() % 10 == 0 ? std::string("NULL") : value; };
            insert += "INSERT INTO " + table + " VALUES (" + std::to_string(i) + ", " +
                      maybe("'group " + std::to_string(rng() % 13) + "'") + ", " +
                      maybe(std::to_string(static_cast<std::int64_t>(rng() % 2001) - 1000)) + ", " +
                      maybe(std::to_string(static_cast<double>(rng() % 100000) / 7.0)) + ", " +
                      maybe(std::to_string(rng() % 100000) + ".25") + ");";
        }
        insert += "COMMIT";
        ASSERT_EQ(Query(*parallel_session_, insert), "");
    }

    std::unique_ptr<Database> parallel_;
    std::unique_ptr<Database> serial_;
    std::unique_ptr<Session> parallel_session_;
    std::unique_ptr<Session> serial_session_;
};

// Counts, integer and DECIMAL sums, min and max, and the groups themselves (in the order the
// scan finds them, when there's no ORDER BY) are exactly a one-thread scan's.
TEST_P(ParallelScanTest, GroupsAndExactAggregatesMatchAOneThreadScan)
{
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    Load("t", seed);
    EXPECT_NE(Both("SELECT g, count(*), count(n), sum(n), min(n), max(n), sum(m), avg(m),"
                   " min(d), max(d), min(g) FROM t GROUP BY g ORDER BY g"),
              "");
    Both("SELECT g, count(*), sum(n) FROM t GROUP BY g"); // groups in the order they appear
    Both("SELECT n % 7, count(*), sum(m) FROM t WHERE d > 100 GROUP BY n % 7");
    Both("SELECT g, n % 3, count(*), sum(n), max(m) FROM t GROUP BY g, n % 3");
    Both("SELECT count(*), sum(n), min(g), max(g), min(m) FROM t WHERE n > 0 AND g <> 'group 3'");
    Both("SELECT count(*) FROM t WHERE g LIKE '%1%' OR n IS NULL");
    Both("SELECT sum(n), count(d) FROM t WHERE id < 0"); // no rows pass
}

// A top-N (ORDER BY ... LIMIT) over a parallel scan keeps each chunk's first rows and merges
// them in chunk order: the same rows as one thread, ties in the table's order (13 groups among
// 2,560 rows, so most rows tie on g), NULLs where the order puts them.
TEST_P(ParallelScanTest, TopNsMatchAOneThreadScan)
{
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    Load("t", seed);
    EXPECT_NE(Both("SELECT id, g FROM t ORDER BY g LIMIT 40"), "");
    EXPECT_NE(Both("SELECT id, g FROM t ORDER BY g DESC LIMIT 300"), "");
    EXPECT_NE(Both("SELECT id, n FROM t ORDER BY n DESC NULLS FIRST LIMIT 25 OFFSET 10"), "");
    EXPECT_NE(Both("SELECT g, n, id FROM t ORDER BY g DESC, n LIMIT 30"), "");
    EXPECT_NE(Both("SELECT id, n * 2 + 1 AS k FROM t WHERE d > 100 ORDER BY k, id DESC LIMIT 15"),
              "");
    EXPECT_EQ(Both("SELECT id FROM t ORDER BY m LIMIT 0"), "");
    EXPECT_EQ(Both("SELECT count(*) FROM (SELECT id FROM t ORDER BY d LIMIT 5000) AS all_rows"),
              "2560\n");
}

// DOUBLE sums are added chunk by chunk: equal to a one-thread scan's but for the last bits.
TEST_P(ParallelScanTest, DoubleSumsAgreeToRounding)
{
    Load("t", 7);
    const auto number = [&](Session &session, const std::string &sql)
    { return std::stod(Query(session, sql)); };
    for (const std::string sql :
         {"SELECT sum(d) FROM t", "SELECT avg(d) FROM t WHERE n > 0", "SELECT avg(n) FROM t"})
    {
        const double parallel = number(*parallel_session_, sql);
        const double serial = number(*serial_session_, sql);
        EXPECT_NEAR(parallel, serial, std::fabs(serial) * 1e-12) << sql;
    }
}

// A BIGINT sum overflows exactly where a one-thread scan's would: not when only a chunk's own
// sum would leave the range, and with the same error when the running total does.
TEST_P(ParallelScanTest, IntegerSumsOverflowWhereAOneThreadScanWould)
{
    Load("t", 11);
    // The first row group's n is huge, a later one's hugely negative: one chunk alone would
    // overflow, the running sum never does.
    ASSERT_EQ(Query(*parallel_session_, "UPDATE t SET n = 9223372036854775000 WHERE id = 0;"
                                        "UPDATE t SET n = -9223372036854775000 WHERE id = 1000;"
                                        "UPDATE t SET n = -9223372036854775000 WHERE id = 1001"),
              "");
    EXPECT_NE(Both("SELECT sum(n) FROM t WHERE id IN (0, 1000) OR id > 2000"), "");
    EXPECT_EQ(Both("SELECT sum(n) FROM t WHERE id IN (0, 1000, 1001)"),
              Query(*serial_session_, "SELECT -9223372036854775000"));
    // And one that does overflow, once two chunks' values meet.
    ASSERT_EQ(Query(*parallel_session_, "UPDATE t SET n = 9223372036854775000 WHERE id = 1000;"
                                        "UPDATE t SET n = 1000000 WHERE id = 2400"),
              "");
    EXPECT_EQ(Both("SELECT sum(n) FROM t WHERE id IN (0, 1000, 2400)").substr(0, 7), "error: ");
}

// Below an aggregate, filters, projections and hash joins that probe with the scan's rows run
// on every worker too (a copy each, probing the one hash table): the answers are a one-thread
// scan's, groups in the same order.
TEST_P(ParallelScanTest, AggregatesOverHashJoinsMatchAOneThreadScan)
{
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    Load("t", seed);
    ASSERT_EQ(Query(*parallel_session_,
                    "CREATE TABLE dims (k BIGINT PRIMARY KEY, label TEXT);"
                    "INSERT INTO dims VALUES (0, 'zero'), (1, 'one'), (2, 'two'), (3, 'three'),"
                    " (5, 'five'), (-4, 'minus four')"),
              "");
    EXPECT_NE(Both("SELECT d.label, count(*), sum(t.n), sum(t.m), min(t.g) FROM t JOIN dims d"
                   " ON d.k = t.n % 7 GROUP BY d.label ORDER BY d.label"),
              "");
    Both("SELECT d.label, count(*), sum(t.m) FROM t JOIN dims d ON d.k = t.n % 7 GROUP BY d.label");
    Both("SELECT d.label, count(*), count(d.k) FROM t LEFT JOIN dims d ON d.k = t.id % 9"
         " GROUP BY d.label");
    Both("SELECT substr(t.g, 1, 7), count(*), sum(t.n) FROM t JOIN dims d ON d.k = t.id % 5"
         " WHERE t.d > 50 AND d.label <> 'two' GROUP BY substr(t.g, 1, 7)");
    Both("SELECT count(*), sum(n), max(m) FROM t WHERE EXISTS (SELECT 1 FROM dims WHERE"
         " dims.k = t.id % 11)");
    Both("SELECT count(*), sum(n) FROM t WHERE NOT EXISTS (SELECT 1 FROM dims WHERE"
         " dims.k = t.id % 11 AND dims.label <> 'one')");
    Both("SELECT d.label, e.label, count(*) FROM t JOIN dims d ON d.k = t.id % 6 JOIN dims e"
         " ON e.k = t.id % 4 GROUP BY d.label, e.label ORDER BY d.label, e.label");
    // Joins that hash the small side and hand on its rows at the end: the dims no row of t
    // matched (a LEFT JOIN run as a RIGHT JOIN), and dims with (without) a matching row.
    Both("SELECT d.label, count(t.id), sum(t.n) FROM dims d LEFT JOIN t ON t.n % 9 = d.k"
         " AND t.d > 1000 GROUP BY d.label ORDER BY d.label");
    Both("SELECT d.label, count(t.id) FROM dims d LEFT JOIN t ON t.n % 9 = d.k GROUP BY d.label");
    Both("SELECT count(*), min(label) FROM dims WHERE EXISTS (SELECT 1 FROM t WHERE"
         " t.n % 4 = dims.k AND t.g <> 'group 2')");
    Both("SELECT count(*), min(label) FROM dims WHERE NOT EXISTS (SELECT 1 FROM t WHERE"
         " t.n % 4 = dims.k)");
    EXPECT_EQ(Query(*parallel_session_,
                    "EXPLAIN SELECT count(*) FROM dims WHERE EXISTS (SELECT 1 FROM t WHERE"
                    " t.n % 4 = dims.k)"),
              "Project count(*)\n"
              "  Aggregate count(*)\n"
              "    SemiJoin ON ((t.n % 4) = dims.k) HASHING LEFT\n"
              "      Scan dims [k]\n"
              "      Scan t [n]\n");
}

// With a cache too small for the table, the workers' reads miss and evict one another's pages
// all the time, through the one shared pool (what ThreadSanitizer checks in CI).
TEST_P(ParallelScanTest, WorkersShareASmallCache)
{
    Load("t", 3);
    DatabaseOptions small;
    small.threads = 4;
    small.cache_pages = 24;
    std::unique_ptr<Database> squeezed = parallel_->Connect(small).Value();
    Session session(*squeezed);
    for (const std::string sql :
         {"SELECT g, count(*), sum(n), min(m), max(d) FROM t GROUP BY g ORDER BY g",
          "SELECT count(*), sum(n) FROM t WHERE g <> 'group 1'",
          "SELECT g, sum(m) FROM t GROUP BY g"})
    {
        EXPECT_EQ(Query(session, sql), Query(*serial_session_, sql)) << sql;
    }
}

INSTANTIATE_TEST_SUITE_P(Layouts, ParallelScanTest, testing::Values("row", "column"),
                         [](const testing::TestParamInfo<const char *> &layout)
                         { return std::string(layout.param); });

} // namespace
} // namespace mapsql
