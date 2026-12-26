// Aggregates over whole row groups (AggregateOperator, TableStore::Totals) checked against the same
// aggregates written so that they can't use the totals: every column read through `+ 0` (or
// `|| ''`), which reads the rows one by one. Random tables with small row groups, NULLs, sums
// that overflow, and rows deleted and added between the queries.

#include "engine/session.h"
#include "support/random.h"

#include <gtest/gtest.h>

#include <memory>
#include <random>
#include <string>
#include <vector>

namespace mapsql
{
namespace
{

// A statement's rows as text, or "error <code>" (the messages name the expressions, which differ).
std::string Outcome(Session &session, const std::string &sql)
{
    const Result<std::vector<StatementResult>> results = session.Run(sql);
    if (!results.IsOk())
    {
        return "error " + std::string(ErrorCodeName(results.GetStatus().Code()));
    }
    std::string text;
    for (const std::vector<Value> &row : results->back().rows)
    {
        for (const Value &value : row)
        {
            text += value.ToString() + " ";
        }
        text += "\n";
    }
    return text;
}

TEST(RowGroupTotalsTest, TotalsGiveWhatReadingTheRowsGives)
{
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    std::mt19937_64 rng(seed);
    const auto pick = [&](std::int64_t low, std::int64_t high)
    { return std::uniform_int_distribution<std::int64_t>(low, high)(rng); };
    // Each aggregate, as the totals can take it and as they can't.
    const std::vector<std::pair<std::string, std::string>> aggregates = {
        {"count(*)", "count(*)"},       {"count(v)", "count(v + 0)"}, {"sum(v)", "sum(v + 0)"},
        {"min(v)", "min(v + 0)"},       {"max(v)", "max(v + 0)"},     {"sum(d)", "sum(d + 0)"},
        {"avg(d)", "avg(d + 0)"},       {"min(s)", "min(s || '')"},   {"max(s)", "max(s || '')"},
        {"count(s)", "count(s || '')"}, {"min(at)", "min(at + 0)"},   {"max(at)", "max(at + 0)"},
    };
    for (std::uint64_t round = 0; round < 10 * test::TestScale(); ++round)
    {
        SCOPED_TRACE("round " + std::to_string(round));
        std::unique_ptr<Database> database = Database::InMemory().Value();
        Session session(*database);
        const std::string layout =
            std::vector<std::string>{"row", "column", "pax"}[static_cast<std::size_t>(pick(0, 2))];
        ASSERT_TRUE(session
                        .Run("CREATE TABLE t (at BIGINT, v BIGINT, d DECIMAL(12, 2), s TEXT) WITH "
                             "LAYOUT '{\"layout\": \"" +
                             layout + "\", \"row_group_size\": " + std::to_string(pick(1, 8)) +
                             "}'")
                        .IsOk());
        if (pick(0, 1) == 0)
        {
            ASSERT_TRUE(session.Run("CREATE INDEX t_at ON t USING zonemap (at)").IsOk());
        }
        std::int64_t next = 0;
        const auto insert = [&](std::int64_t count)
        {
            for (std::int64_t i = 0; i < count; ++i, ++next)
            {
                const std::string at = pick(0, 9) == 0 ? "NULL" : std::to_string(next);
                const std::string v = pick(0, 6) == 0 ? "NULL"
                                      : pick(0, 20) == 0
                                          ? std::to_string(pick(0, 1) == 0 ? 4000000000000000000
                                                                           : -4000000000000000000)
                                          : std::to_string(pick(-1000, 1000));
                const std::string d =
                    pick(0, 6) == 0 ? "NULL" : std::to_string(pick(-99999, 99999)) + ".25";
                const std::string s =
                    pick(0, 6) == 0 ? "NULL" : "'w" + std::to_string(pick(0, 30)) + "'";
                ASSERT_TRUE(
                    session
                        .Run("INSERT INTO t VALUES (" + at + ", " + v + ", " + d + ", " + s + ")")
                        .IsOk());
            }
        };
        insert(pick(0, 60));
        for (int query = 0; query < 40; ++query)
        {
            switch (pick(0, 5))
            {
            case 0:
                ASSERT_TRUE(session.Run("DELETE FROM t WHERE at = " + std::to_string(pick(0, next)))
                                .IsOk());
                break;
            case 1:
                insert(pick(1, 5));
                break;
            default:
                break;
            }
            std::string fast;
            std::string slow;
            for (const auto &[with, without] : aggregates)
            {
                if (pick(0, 2) == 0 || fast.empty())
                {
                    fast += (fast.empty() ? "" : ", ") + with;
                    slow += (slow.empty() ? "" : ", ") + without;
                }
            }
            const std::int64_t a = pick(-2, next + 2);
            const std::int64_t b = pick(-2, next + 2);
            const std::vector<std::pair<std::string, std::string>> filters = {
                {"", ""},
                {" WHERE at >= " + std::to_string(a), " WHERE at + 0 >= " + std::to_string(a)},
                {" WHERE at < " + std::to_string(b), " WHERE at + 0 < " + std::to_string(b)},
                {" WHERE at BETWEEN " + std::to_string(a) + " AND " + std::to_string(b),
                 " WHERE at + 0 BETWEEN " + std::to_string(a) + " AND " + std::to_string(b)},
                {" WHERE at = " + std::to_string(a), " WHERE at + 0 = " + std::to_string(a)},
                {" WHERE at > " + std::to_string(a) + " AND v <= 500",
                 " WHERE at + 0 > " + std::to_string(a) + " AND v + 0 <= 500"},
            };
            const auto &[where, where_slow] = filters[static_cast<std::size_t>(pick(0, 5))];
            const std::string sql = "SELECT " + fast + " FROM t" + where;
            ASSERT_EQ(Outcome(session, sql),
                      Outcome(session, "SELECT " + slow + " FROM t" + where_slow))
                << sql;
        }
    }
}

} // namespace
} // namespace mapsql
