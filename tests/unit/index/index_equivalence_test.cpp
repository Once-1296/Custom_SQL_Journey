// Indexes never change a result (Part 8's done-when criterion): random queries over a table of
// every kind of column, with indexes of every kind on it, give the same rows (or the same error)
// whether the optimizer may use the indexes or not. The SQLite differential test checks the same
// for its queries; this one aims at what it doesn't make: SMALLINT, INTEGER, DECIMAL, REAL,
// VARCHAR and DATE columns compared with constants of other types, out of range, inexact, NULL.

#include "catalog/database.h"
#include "engine/session.h"
#include "support/random.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <random>
#include <set>
#include <string>
#include <vector>

namespace mapsql
{
namespace
{

struct Outcome
{
    std::vector<std::string> rows; // sorted
    std::string error;
    bool operator==(const Outcome &) const = default;
};

Outcome RunQuery(Session &session, const std::string &sql)
{
    Outcome outcome;
    const Result<std::vector<StatementResult>> results = session.Run(sql);
    if (!results.IsOk())
    {
        outcome.error = results.GetStatus().Message();
        return outcome;
    }
    for (const std::vector<Value> &row : results->back().rows)
    {
        std::string text;
        for (const Value &value : row)
        {
            text += value.ToString() + "\t";
        }
        outcome.rows.push_back(std::move(text));
    }
    std::sort(outcome.rows.begin(), outcome.rows.end());
    return outcome;
}

class Queries
{
public:
    explicit Queries(std::uint64_t seed) : random_(seed) {}

    std::string Table() const
    {
        // j counts the rows up, as IDs and dates usually arrive: what zone maps are for.
        return "CREATE TABLE t (a SMALLINT, b INTEGER, c BIGINT, d DECIMAL(6, 2), e DOUBLE, "
               "f REAL, g TEXT, h VARCHAR(5), i DATE, j BIGINT) "
               R"(WITH LAYOUT '{"layout": "pax", "row_group_size": 16}')";
    }

    std::string Rows()
    {
        std::string sql = "INSERT INTO t VALUES ";
        for (int r = 0; r < 300; ++r)
        {
            sql += r > 0 ? ", (" : "(";
            for (char column = 'a'; column <= 'i'; ++column)
            {
                sql +=
                    (column > 'a' ? ", " : "") + (Chance(8) ? std::string("NULL") : Value(column));
            }
            sql += ", " + (Chance(20) ? std::string("NULL") : std::to_string(r)) + ")";
        }
        return sql;
    }

    std::vector<std::string> Indexes()
    {
        return {"CREATE INDEX ia ON t (a)",
                "CREATE INDEX ib ON t (b DESC, g)",
                "CREATE INDEX ic ON t USING hash (c)",
                "CREATE INDEX id ON t (d)",
                "CREATE INDEX ie ON t (e DESC)",
                "CREATE INDEX if_ ON t (f)",
                "CREATE INDEX ig ON t (g)",
                "CREATE INDEX ih ON t USING hash (h)",
                "CREATE INDEX ii ON t (i)",
                "CREATE INDEX iz ON t USING zonemap (b, d, i)",
                "CREATE INDEX ij ON t USING zonemap (j)"};
    }

    std::string Query()
    {
        std::string where = Condition();
        if (Chance(3))
        {
            where += " AND " + Condition();
        }
        return "SELECT * FROM t WHERE " + where;
    }

private:
    bool Chance(int one_in) { return random_() % static_cast<std::uint64_t>(one_in) == 0; }
    std::int64_t Between(std::int64_t low, std::int64_t high)
    {
        return low +
               static_cast<std::int64_t>(random_() % static_cast<std::uint64_t>(high - low + 1));
    }

    // A value for a column, as the rows hold them: small ranges, so keys repeat.
    std::string Value(char column)
    {
        switch (column)
        {
        case 'a':
        case 'b':
        case 'c':
            return std::to_string(Between(-20, 20));
        case 'd':
            return std::to_string(Between(-5, 5)) + "." + std::to_string(Between(0, 3)) + "0";
        case 'e':
        case 'f':
            return std::to_string(Between(-4, 4)) + (Chance(2) ? ".5" : ".0");
        case 'j':
            return std::to_string(Between(-10, 310));
        case 'g':
        case 'h':
        {
            const char *words[] = {"", "a", "ab", "abc", "b", "ba", "zz"};
            return "'" + std::string(words[static_cast<std::size_t>(Between(0, 6))]) + "'";
        }
        default:
            return "CAST('2026-01-" + std::to_string(10 + Between(0, 9)) + "' AS DATE)";
        }
    }

    // A constant to compare a column with: often of the column's kind, sometimes of another, out
    // of range, inexact or NULL.
    std::string Constant(char column)
    {
        switch (Between(0, 9))
        {
        case 0:
            return "NULL";
        case 1:
            return std::to_string(Between(-1, 1) * 40000); // beyond SMALLINT
        case 2:
            return std::to_string(Between(-3, 3)) + ".25"; // a DECIMAL between keys
        case 3:
            return std::to_string(Between(-3, 3)) + ".5e0"; // a DOUBLE
        case 4:
            return "CAST(" + std::to_string(Between(-20, 20)) + " AS SMALLINT)";
        default:
            break;
        }
        if (column == 'h' && Chance(3))
        {
            return "'abcdef'"; // longer than VARCHAR(5) allows
        }
        return Value(column);
    }

    std::string Condition()
    {
        const char column = static_cast<char>('a' + Between(0, 9));
        const std::string name(1, column);
        switch (Between(0, 4))
        {
        case 0:
            return name + " IN (" + Constant(column) + ", " + Constant(column) + ", " +
                   Constant(column) + ")";
        case 1:
            return name + " BETWEEN " + Constant(column) + " AND " + Constant(column);
        case 2:
            return Constant(column) + " " +
                   std::vector<std::string>{"=", "<", "<=", ">",
                                            ">="}[static_cast<std::size_t>(Between(0, 4))] +
                   " " + name;
        default:
            return name + " " +
                   std::vector<std::string>{
                       "=", "=", "<", "<=", ">", ">="}[static_cast<std::size_t>(Between(0, 5))] +
                   " " + Constant(column);
        }
    }

    std::mt19937_64 random_;
};

TEST(IndexEquivalenceTest, IndexesNeverChangeAResult)
{
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    Queries queries(seed);
    std::unique_ptr<Database> database = Database::InMemory().Value();
    Session session(*database);
    const Result<std::vector<StatementResult>> created = session.Run(queries.Table());
    ASSERT_TRUE(created.IsOk()) << created.GetStatus();
    const Result<std::vector<StatementResult>> filled = session.Run(queries.Rows());
    ASSERT_TRUE(filled.IsOk()) << filled.GetStatus();
    for (const std::string &index : queries.Indexes())
    {
        ASSERT_TRUE(session.Run(index).IsOk()) << index;
    }
    const std::uint64_t count = 400 * test::TestScale();
    std::uint64_t used = 0;
    for (std::uint64_t i = 0; i < count; ++i)
    {
        const std::string sql = queries.Query();
        const Outcome with = RunQuery(session, sql);
        session.SetUseIndexes(false);
        const Outcome without = RunQuery(session, sql);
        session.SetUseIndexes(true);
        ASSERT_EQ(with, without) << sql << "\nwith indexes: " << with.rows.size() << " rows "
                                 << with.error << "\nwithout: " << without.rows.size() << " rows "
                                 << without.error;
        const Result<std::vector<StatementResult>> plan = session.Run("EXPLAIN " + sql);
        if (plan.IsOk())
        {
            for (const std::vector<Value> &line : plan->back().rows)
            {
                if (line[0].GetBytes().find("USING ") != std::string_view::npos)
                {
                    ++used;
                    break;
                }
            }
        }
    }
    // Make sure the indexes were really in play.
    EXPECT_GT(used, count / 3) << used << " of " << count << " queries used an index";
}

} // namespace
} // namespace mapsql

namespace mapsql
{
namespace
{

// A scan re-checks every row an index finds, so an index that found too many rows would only be
// slow; this checks that a B+tree finds exactly the rows its bounds describe, ascending and
// descending, NULLs never included.
TEST(IndexFindTest, ABTreeFindsExactlyTheRowsWithinItsBounds)
{
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    std::mt19937_64 random(seed);
    std::unique_ptr<Database> database = Database::InMemory().Value();
    Table &table = *database
                        ->CreateTable({"t",
                                       {{"x", LogicalType::Integer(), false, std::nullopt},
                                        {"y", LogicalType::Integer(), false, std::nullopt}}},
                                      RowLayout(2))
                        .Value();
    std::vector<std::pair<std::optional<int>, std::optional<int>>> rows;
    for (int i = 0; i < 400; ++i)
    {
        const auto value = [&]() -> std::optional<int>
        {
            if (random() % 10 == 0)
            {
                return std::nullopt;
            }
            return static_cast<int>(random() % 21) - 10;
        };
        rows.emplace_back(value(), value());
        const auto as_value = [](std::optional<int> v)
        { return v ? Value::Integer(*v) : Value::Null(LogicalType::Integer()); };
        ASSERT_TRUE(table
                        .Insert(std::vector<Value>{as_value(rows.back().first),
                                                   as_value(rows.back().second)})
                        .IsOk());
    }
    for (const bool descending : {false, true})
    {
        const std::string name = descending ? "down" : "up";
        ASSERT_TRUE(
            database
                ->CreateIndex("t", {name, IndexKind::kBTree, false, {0, 1}, {false, descending}})
                .IsOk());
        auto *index = cast<BTreeIndex>(table.FindIndex(name));
        for (int trial = 0; trial < 300; ++trial)
        {
            const int x = static_cast<int>(random() % 21) - 10;
            const int low = static_cast<int>(random() % 25) - 12;
            const int high = low + static_cast<int>(random() % 8);
            const bool low_inclusive = random() % 2 == 0;
            const bool high_inclusive = random() % 2 == 0;
            const bool has_low = random() % 4 != 0;
            const bool has_high = random() % 4 != 0;
            std::set<std::uint64_t> expected;
            std::uint64_t id = 0;
            for (const auto &[row_x, row_y] : rows)
            {
                const bool in = row_x == x && row_y &&
                                (!has_low || (low_inclusive ? *row_y >= low : *row_y > low)) &&
                                (!has_high || (high_inclusive ? *row_y <= high : *row_y < high));
                if (in)
                {
                    expected.insert(id);
                }
                ++id;
            }
            const std::vector<Value> equal = {Value::Integer(x)};
            const std::optional<KeyBound> low_bound =
                has_low ? std::optional<KeyBound>(KeyBound{Value::Integer(low), low_inclusive})
                        : std::nullopt;
            const std::optional<KeyBound> high_bound =
                has_high ? std::optional<KeyBound>(KeyBound{Value::Integer(high), high_inclusive})
                         : std::nullopt;
            std::set<std::uint64_t> found;
            const std::vector<RowId> rows_found = index->Find(equal, low_bound, high_bound).Value();
            for (const RowId row : rows_found)
            {
                found.insert(row.Value());
            }
            if (!has_low && !has_high)
            {
                // No bound: every row with x, NULL y included.
                expected.clear();
                std::uint64_t n = 0;
                for (const auto &[row_x, row_y] : rows)
                {
                    if (row_x == x)
                    {
                        expected.insert(n);
                    }
                    ++n;
                }
            }
            ASSERT_EQ(found, expected)
                << name << " x = " << x << ", y from " << low << " (" << has_low << low_inclusive
                << ") to " << high << " (" << has_high << high_inclusive << ")";
        }
    }
}

// For an index join that takes only each key's first rows (and the rows tied with the last), a
// B+tree reports where each run of rows with one key starts, in key order.
TEST(IndexFindTest, ABTreeReportsWhereEachKeyStarts)
{
    std::unique_ptr<Database> database = Database::InMemory().Value();
    Table &table = *database
                        ->CreateTable({"t",
                                       {{"x", LogicalType::Integer(), false, std::nullopt},
                                        {"y", LogicalType::Integer(), false, std::nullopt}}},
                                      RowLayout(2))
                        .Value();
    // Rows 0 to 7, as (x, y).
    for (const auto &[x, y] : std::vector<std::pair<int, int>>{
             {1, 30}, {1, 10}, {2, 10}, {1, 30}, {1, 20}, {1, 10}, {1, 30}, {1, 40}})
    {
        ASSERT_TRUE(table.Insert(std::vector<Value>{Value::Integer(x), Value::Integer(y)}).IsOk());
    }
    ASSERT_TRUE(
        database->CreateIndex("t", {"by_x_y", IndexKind::kBTree, false, {0, 1}, {false, false}})
            .IsOk());
    auto *index = cast<BTreeIndex>(table.FindIndex("by_x_y"));
    std::vector<RowId> rows;
    std::vector<std::uint32_t> runs;
    const std::vector<Value> x = {Value::Integer(1)};
    ASSERT_TRUE(index->FindInto(x, std::nullopt, std::nullopt, rows, &runs).IsOk());
    std::vector<std::uint64_t> ids;
    for (const RowId row : rows)
    {
        ids.push_back(row.Value());
    }
    // y = 10: rows 1, 5; y = 20: row 4; y = 30: rows 0, 3, 6; y = 40: row 7.
    EXPECT_EQ(ids, (std::vector<std::uint64_t>{1, 5, 4, 0, 3, 6, 7}));
    EXPECT_EQ(runs, (std::vector<std::uint32_t>{0, 2, 3, 6}));
}

} // namespace
} // namespace mapsql
