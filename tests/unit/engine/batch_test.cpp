// Batches (Session::ExecuteBatch): a statement run once for each row of parameter values, as one
// statement. A batch must leave what running its rows one by one leaves, and nothing when a row
// fails; an INSERT ... VALUES (?, ...) takes the whole batch in one run.

#include "client/connection.h"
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

// A result's rows as text, "1,ada; 2,bob", or "error: ...".
std::string Text(const Result<StatementResult> &result)
{
    if (!result.IsOk())
    {
        return "error: " + result.GetStatus().Message();
    }
    std::string text;
    for (const std::vector<Value> &row : result->rows)
    {
        text += text.empty() ? "" : "; ";
        for (std::size_t i = 0; i < row.size(); ++i)
        {
            text += (i > 0 ? "," : "") + row[i].ToString();
        }
    }
    return text;
}

class BatchTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        database_ = Database::InMemory().Value();
        session_ = std::make_unique<Session>(*database_);
        Script("CREATE TABLE items (id BIGINT PRIMARY KEY, name TEXT NOT NULL, price DOUBLE"
               " DEFAULT 1.5, CHECK (price >= 0))");
    }

    Result<StatementResult> Batch(const std::string &sql, std::vector<std::vector<Value>> rows)
    {
        return ExecuteBatchOn(*session_, sql, rows, &cache_);
    }
    std::string Query(const std::string &sql)
    {
        const Result<std::vector<StatementResult>> results = session_->Run(sql);
        return results.IsOk() ? Text(results->back()) : "error: " + results.GetStatus().Message();
    }
    void Script(const std::string &sql) { ASSERT_TRUE(session_->Run(sql).IsOk()) << sql; }

    std::unique_ptr<Database> database_;
    std::unique_ptr<Session> session_;
    ParseCache cache_;
};

std::vector<Value> Item(std::int64_t id, const std::string &name, double price)
{
    return {Value::BigInt(id), Value::Text(name), Value::Double(price)};
}

TEST_F(BatchTest, AnInsertTakesEveryRowOfTheBatch)
{
    const Result<StatementResult> inserted =
        Batch("INSERT INTO items VALUES (?, ?, ?)",
              {Item(1, "apple", 1.25), Item(2, "pear", 2.5), Item(3, "fig", 3.75)});
    ASSERT_TRUE(inserted.IsOk()) << inserted.GetStatus();
    EXPECT_EQ(inserted->changed, 3u);
    EXPECT_EQ(inserted->text, "INSERT 3");
    EXPECT_EQ(Query("SELECT id, name, price FROM items ORDER BY id"),
              "1,apple,1.25; 2,pear,2.5; 3,fig,3.75");
}

TEST_F(BatchTest, DefaultsAndChecksApplyToEachRow)
{
    EXPECT_EQ(
        Text(Batch("INSERT INTO items (id, name) VALUES (?, ?) RETURNING id, price",
                   {{Value::BigInt(1), Value::Text("a")}, {Value::BigInt(2), Value::Text("b")}})),
        "1,1.5; 2,1.5");
    EXPECT_EQ(
        Text(Batch("INSERT INTO items VALUES (?, ?, ?)", {Item(3, "c", 1.0), Item(4, "d", -1.0)})),
        "error: a row of items breaks the CHECK constraint items_check: price >= 0");
    EXPECT_EQ(Query("SELECT count(*) FROM items"), "2");
}

TEST_F(BatchTest, AFailingRowLeavesNothingOfTheBatch)
{
    Script("INSERT INTO items VALUES (2, 'pear', 2.5)");
    EXPECT_EQ(Text(Batch("INSERT INTO items VALUES (?, ?, ?)",
                         {Item(1, "apple", 1.25), Item(2, "again", 9.0), Item(3, "fig", 3.75)})),
              "error: rows of items would share (id) = (2), which the PRIMARY KEY items_pkey "
              "forbids");
    EXPECT_EQ(Query("SELECT id FROM items ORDER BY id"), "2");
    // In a transaction too, where the batch is undone and the transaction goes on.
    Script("BEGIN; INSERT INTO items VALUES (5, 'kiwi', 0.5)");
    EXPECT_EQ(Text(Batch("INSERT INTO items VALUES (?, ?, ?)",
                         {Item(6, "lime", 0.75), Item(6, "lime", 0.75)})),
              "error: rows of items would share (id) = (6), which the PRIMARY KEY items_pkey "
              "forbids");
    Script("COMMIT");
    EXPECT_EQ(Query("SELECT id FROM items ORDER BY id"), "2; 5");
}

TEST_F(BatchTest, RowsWithNullsOrOtherTypesStillGoInOneByOne)
{
    const Result<StatementResult> inserted =
        Batch("INSERT INTO items VALUES (?, ?, ?)",
              {Item(1, "apple", 1.25),
               {Value::BigInt(2), Value::Text("pear"), Value::Null(LogicalType::Double())},
               {Value::BigInt(3), Value::Text("fig"), Value::BigInt(4)}});
    ASSERT_TRUE(inserted.IsOk()) << inserted.GetStatus();
    EXPECT_EQ(inserted->changed, 3u);
    EXPECT_EQ(Query("SELECT id, price FROM items ORDER BY id"), "1,1.25; 2,NULL; 3,4.0");
}

TEST_F(BatchTest, NullsBetweenAColumnsValuesShareOnePlan)
{
    // A NULL-able column as a loader's rows have it: NULLs (untyped, as mapsql_bind_null
    // makes them) first and between its values. The plan is bound with the column's type.
    std::vector<std::vector<Value>> rows;
    for (std::int64_t id = 1; id <= 6; ++id)
    {
        rows.push_back({Value::BigInt(id), Value::Text("n"),
                        id % 2 == 1 ? Value() : Value::Double(static_cast<double>(id))});
    }
    const std::uint64_t before = session_->PlansMade();
    const Result<StatementResult> inserted = Batch("INSERT INTO items VALUES (?, ?, ?)", rows);
    ASSERT_TRUE(inserted.IsOk()) << inserted.GetStatus();
    EXPECT_EQ(inserted->changed, 6u);
    EXPECT_EQ(session_->PlansMade() - before, 1u);
    EXPECT_EQ(Query("SELECT id, price FROM items ORDER BY id"),
              "1,NULL; 2,2.0; 3,NULL; 4,4.0; 5,NULL; 6,6.0");
    // A NULL where a NOT NULL column wants a value fails the whole batch, as row by row.
    EXPECT_EQ(Text(Batch("INSERT INTO items VALUES (?, ?, ?)",
                         {Item(7, "a", 1.0), {Value::BigInt(8), Value(), Value::Double(1)}})),
              Text(Batch("INSERT INTO items VALUES (?, ?, ?)",
                         {{Value::BigInt(8), Value(), Value::Double(1)}})));
    EXPECT_EQ(Query("SELECT count(*) FROM items"), "6");
}

TEST_F(BatchTest, NullsBetweenValuesShareOnePlanOutsideAValuesToo)
{
    // Here a NULL is a key to look up, which finds nothing, and a value to set.
    Script("INSERT INTO items VALUES (1, 'apple', 1.25), (2, 'pear', 2.5), (3, 'fig', 3.75)");
    std::uint64_t before = session_->PlansMade();
    const Result<StatementResult> updated =
        Batch("UPDATE items SET price = ? WHERE id = ?", {{Value::Double(9), Value::BigInt(1)},
                                                          {Value(), Value::BigInt(2)},
                                                          {Value::Double(7), Value()}});
    ASSERT_TRUE(updated.IsOk()) << updated.GetStatus();
    EXPECT_EQ(updated->changed, 2u);
    EXPECT_EQ(session_->PlansMade() - before, 1u);
    EXPECT_EQ(Query("SELECT id, price FROM items ORDER BY id"), "1,9.0; 2,NULL; 3,3.75");
    // And a NULL looked up through an index of a column that holds NULLs finds no row.
    Script("CREATE INDEX items_by_price ON items (price)");
    EXPECT_EQ(Text(Batch("SELECT id FROM items WHERE price = ?",
                         {{Value::Double(9)}, {Value()}, {Value::Double(3.75)}})),
              "1; 3");
    Script("DROP INDEX items_by_price; CREATE INDEX items_by_price ON items USING hash (price)");
    before = session_->PlansMade();
    EXPECT_EQ(Text(Batch("SELECT id FROM items WHERE price = ?",
                         {{Value::Double(3.75)}, {Value()}, {Value::Double(9)}})),
              "3; 1");
    EXPECT_EQ(session_->PlansMade() - before, 1u);
}

TEST_F(BatchTest, APlanMadeForTheFirstRowsValuesIsNotUsedForTheOthers)
{
    // A NULL is bound as a constant, and round(x, ?) looks at its digits while binding: a plan
    // made with the first row's values is right for that row only, so each row is bound afresh.
    ASSERT_TRUE(Batch("INSERT INTO items VALUES (?, ?, ?)",
                      {{Value::BigInt(1), Value::Text("a"), Value::Null(LogicalType::Double())},
                       Item(2, "b", 2.5),
                       Item(3, "c", 4.0)})
                    .IsOk());
    EXPECT_EQ(Query("SELECT id, price FROM items ORDER BY id"), "1,NULL; 2,2.5; 3,4.0");
    Script("CREATE TABLE amounts (id BIGINT, amount DECIMAL(12, 4))");
    ASSERT_TRUE(Batch("INSERT INTO amounts VALUES (?, round(CAST(? AS DECIMAL(12, 4)), ?))",
                      {{Value::BigInt(1), Value::Text("3.14159"), Value::BigInt(2)},
                       {Value::BigInt(2), Value::Text("3.14159"), Value::BigInt(3)},
                       {Value::BigInt(3), Value::Text("3.14159"), Value::BigInt(0)}})
                    .IsOk());
    EXPECT_EQ(Query("SELECT id, amount FROM amounts ORDER BY id"), "1,3.1400; 2,3.1420; 3,3.0000");
}

TEST_F(BatchTest, AStatementWithParametersElsewhereRunsOncePerRow)
{
    Script("INSERT INTO items VALUES (1, 'apple', 1.25), (2, 'pear', 2.5), (3, 'fig', 3.75)");
    const Result<StatementResult> updated = Batch("UPDATE items SET price = price * ? WHERE id = ?",
                                                  {{Value::Double(2), Value::BigInt(1)},
                                                   {Value::Double(10), Value::BigInt(3)},
                                                   {Value::Double(5), Value::BigInt(9)}});
    ASSERT_TRUE(updated.IsOk()) << updated.GetStatus();
    EXPECT_EQ(updated->changed, 2u);
    EXPECT_EQ(updated->text, "UPDATE 2");
    EXPECT_EQ(Query("SELECT id, price FROM items ORDER BY id"), "1,2.5; 2,2.5; 3,37.5");
    EXPECT_EQ(Text(Batch("SELECT name FROM items WHERE id = ?",
                         {{Value::BigInt(3)}, {Value::BigInt(1)}})),
              "fig; apple");
    EXPECT_EQ(Text(Batch("BEGIN", {{}})),
              "error: a batch runs a query, INSERT, UPDATE or DELETE, once for each row");
}

TEST_F(BatchTest, BatchesLeaveWhatRowByRowLeaves)
{
    // Random batches, now and then with a duplicate key or a NULL name, against the same rows
    // inserted one statement at a time on a second database.
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    std::mt19937_64 rng(seed);
    std::unique_ptr<Database> other = Database::InMemory().Value();
    Session one_by_one(*other);
    ASSERT_TRUE(one_by_one
                    .Run("CREATE TABLE items (id BIGINT PRIMARY KEY, name TEXT NOT NULL, price"
                         " DOUBLE DEFAULT 1.5, CHECK (price >= 0))")
                    .IsOk());
    const std::string insert = "INSERT INTO items VALUES (?, ?, ?)";
    for (int round = 0; round < 40 * static_cast<int>(test::TestScale()); ++round)
    {
        std::vector<std::vector<Value>> rows;
        for (int r = static_cast<int>(rng() % 50); r >= 0; --r)
        {
            const auto id = static_cast<std::int64_t>(rng() % 2000);
            rows.push_back(
                rng() % 30 == 0
                    ? std::vector<Value>{Value::BigInt(id), Value::Null(LogicalType::Text()),
                                         Value::Double(1)}
                    : Item(id, "n" + std::to_string(id), static_cast<double>(rng() % 100) - 2));
        }
        const bool batched = Batch(insert, rows).IsOk();
        // The same rows as one statement each, in a transaction undone if any fails.
        ASSERT_TRUE(one_by_one.Run("BEGIN").IsOk());
        bool each = true;
        for (const std::vector<Value> &row : rows)
        {
            each = each && ExecuteOn(one_by_one, insert, row).IsOk();
        }
        ASSERT_TRUE(one_by_one.Run(each ? "COMMIT" : "ROLLBACK").IsOk());
        ASSERT_EQ(batched, each) << "round " << round;
    }
    const std::string all = "SELECT id, name, price FROM items ORDER BY id";
    const Result<std::vector<StatementResult>> theirs = one_by_one.Run(all);
    ASSERT_TRUE(theirs.IsOk());
    EXPECT_EQ(Query(all), Text(theirs->back()));
}

} // namespace
} // namespace mapsql
