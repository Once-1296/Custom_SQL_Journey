// Kept plans: a connection runs a prepared statement again on the plan it kept the first time
// (engine/session.h, PlanSlot). Each test runs statements the way a connection does, through its
// cache, and checks the answers are the ones binding the statement afresh gives.

#include "client/connection.h"
#include "engine/session.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace mapsql
{
namespace
{

// The rows of a statement's last result as text, "1,ada; 2,bob", its message ("INSERT 1") when
// it returns none, or "error: ..." when it fails.
std::string Text(const Result<std::vector<StatementResult>> &results)
{
    if (!results.IsOk())
    {
        return "error: " + results.GetStatus().Message();
    }
    const StatementResult &result = results->back();
    if (result.columns.empty())
    {
        return result.text;
    }
    std::string text;
    for (const std::vector<Value> &row : result.rows)
    {
        text += text.empty() ? "" : "; ";
        for (std::size_t i = 0; i < row.size(); ++i)
        {
            text += (i > 0 ? "," : "") + row[i].ToString();
        }
    }
    return text;
}

class PlanCacheTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        DatabaseOptions options;
        options.password_iterations = 1000;
        database_ = Database::InMemory(options).Value();
        session_ = std::make_unique<Session>(*database_);
        Script("CREATE TABLE items (id BIGINT PRIMARY KEY, name TEXT, price DOUBLE);"
               "INSERT INTO items VALUES (1, 'apple', 1.25), (2, 'pear', 2.5), (3, 'fig', 3.75)");
    }

    // A statement as a connection runs it: through its cache, with these parameter values.
    std::string Run(const std::string &sql, std::vector<Value> values = {})
    {
        return Text(ExecuteOn(*session_, sql, values, &cache_));
    }
    // The same statement bound and planned afresh, as it would be without a cache.
    std::string Fresh(const std::string &sql, std::vector<Value> values = {})
    {
        return Text(ExecuteOn(*session_, sql, values));
    }
    // Whether the cache keeps a plan for the text.
    bool Kept(const std::string &sql) { return cache_.Get(sql).Value()->plan.HasPlan(); }

    void Script(const std::string &sql) { ASSERT_TRUE(session_->Run(sql).IsOk()) << sql; }

    std::unique_ptr<Database> database_;
    std::unique_ptr<Session> session_;
    ParseCache cache_;
};

TEST_F(PlanCacheTest, EachRunOfAKeptPlanUsesItsOwnValues)
{
    const std::string lookup = "SELECT name FROM items WHERE id = ?";
    EXPECT_EQ(Run(lookup, {Value::BigInt(1)}), "apple");
    EXPECT_TRUE(Kept(lookup));
    EXPECT_EQ(Run(lookup, {Value::BigInt(3)}), "fig");
    EXPECT_EQ(Run(lookup, {Value::BigInt(2)}), "pear");
    EXPECT_EQ(Run(lookup, {Value::BigInt(9)}), "");
}

TEST_F(PlanCacheTest, KeptPlansChangeRowsWithTheirOwnValues)
{
    const std::string insert = "INSERT INTO items VALUES (?, ?, ?)";
    EXPECT_EQ(Run(insert, {Value::BigInt(4), Value::Text("kiwi"), Value::Double(0.5)}), "INSERT 1");
    EXPECT_EQ(Run(insert, {Value::BigInt(5), Value::Text("lime"), Value::Double(0.75)}),
              "INSERT 1");
    EXPECT_EQ(
        Run(insert, {Value::BigInt(5), Value::Text("plum"), Value::Double(1.0)}),
        "error: rows of items would share (id) = (5), which the PRIMARY KEY items_pkey forbids");
    const std::string update = "UPDATE items SET price = price * ? WHERE id = ?";
    EXPECT_EQ(Run(update, {Value::Double(2), Value::BigInt(4)}), "UPDATE 1");
    EXPECT_EQ(Run(update, {Value::Double(10), Value::BigInt(5)}), "UPDATE 1");
    const std::string remove = "DELETE FROM items WHERE id = ?";
    EXPECT_EQ(Run(remove, {Value::BigInt(1)}), "DELETE 1");
    EXPECT_EQ(Run(remove, {Value::BigInt(1)}), "DELETE 0");
    EXPECT_EQ(Run("SELECT id, name, price FROM items ORDER BY id"),
              "2,pear,2.5; 3,fig,3.75; 4,kiwi,1.0; 5,lime,7.5");
}

TEST_F(PlanCacheTest, EachRunOfAKeptPlanReadsTheDataAsItIsThen)
{
    // A subquery's answer, a LIMIT's count and a single row are worked out again every run, by
    // operators kept with the plan (no ORDER BY here: a sort's operators aren't kept yet).
    const std::string dear = "SELECT name FROM items WHERE price > (SELECT avg(price) FROM items)";
    EXPECT_EQ(Run(dear), "fig"); // the average is 2.5
    EXPECT_TRUE(Kept(dear));
    Script("INSERT INTO items VALUES (4, 'melon', 9.5)");
    EXPECT_EQ(Run(dear), "melon"); // and now 4.25
    const std::string first_two = "SELECT name FROM items LIMIT 2";
    EXPECT_EQ(Run(first_two), "apple; pear");
    EXPECT_EQ(Run(first_two), "apple; pear");
    const std::string some = "SELECT name FROM items WHERE id > ? LIMIT 1";
    EXPECT_EQ(Run(some, {Value::BigInt(1)}), "pear");
    EXPECT_EQ(Run(some, {Value::BigInt(2)}), "fig");
    EXPECT_EQ(Run("SELECT ? + 1", {Value::BigInt(1)}), "2");
    EXPECT_EQ(Run("SELECT ? + 1", {Value::BigInt(41)}), "42");
}

TEST_F(PlanCacheTest, AValueOfAnotherTypeGetsAPlanOfItsOwn)
{
    const std::string lookup = "SELECT name FROM items WHERE id = ?";
    for (const Value &value : {Value::BigInt(2), Value::Text("3"), Value::Double(1.0),
                               Value::Text("one"), Value::BigInt(1)})
    {
        EXPECT_EQ(Run(lookup, {value}), Fresh(lookup, {value})) << value.ToString();
    }
}

TEST_F(PlanCacheTest, ANullValueIsBoundAsAConstantAndNotKept)
{
    const std::string lookup = "SELECT name FROM items WHERE id = ? OR ? IS NULL ORDER BY id";
    const std::vector<Value> nulls = {Value::Null(LogicalType::BigInt()),
                                      Value::Null(LogicalType::BigInt())};
    EXPECT_EQ(Run(lookup, nulls), "apple; pear; fig");
    EXPECT_FALSE(Kept(lookup));
    EXPECT_EQ(Run(lookup, {Value::BigInt(2), Value::BigInt(0)}), "pear");
}

TEST_F(PlanCacheTest, AFunctionThatLooksAtItsArgumentIsBoundOnEveryRun)
{
    const std::string rounded = "SELECT round(price, ?) FROM items WHERE id = 3";
    EXPECT_EQ(Run(rounded, {Value::BigInt(0)}), Fresh(rounded, {Value::BigInt(0)}));
    EXPECT_FALSE(Kept(rounded));
    EXPECT_EQ(Run(rounded, {Value::BigInt(1)}), Fresh(rounded, {Value::BigInt(1)}));
}

TEST_F(PlanCacheTest, ChangingTheSchemaMakesANewPlan)
{
    const std::string all = "SELECT * FROM items WHERE id = ?";
    EXPECT_EQ(Run(all, {Value::BigInt(1)}), "1,apple,1.25");
    Script("ALTER TABLE items ADD COLUMN stock BIGINT DEFAULT 7");
    EXPECT_EQ(Run(all, {Value::BigInt(1)}), "1,apple,1.25,7");
    Script("CREATE INDEX items_name ON items (name)");
    const std::string by_name = "SELECT id FROM items WHERE name = ?";
    EXPECT_EQ(Run(by_name, {Value::Text("fig")}), "3");
    Script("DROP INDEX items_name");
    EXPECT_EQ(Run(by_name, {Value::Text("fig")}), "3");
    Script("DROP TABLE items; CREATE TABLE items (id BIGINT, colour TEXT);"
           "INSERT INTO items VALUES (1, 'red')");
    EXPECT_EQ(Run(all, {Value::BigInt(1)}), "1,red");
}

TEST_F(PlanCacheTest, AKeptPlanReadsTheTableItsNameNowMeans)
{
    const std::string all = "SELECT * FROM items WHERE id = ?";
    EXPECT_EQ(Run(all, {Value::BigInt(1)}), "1,apple,1.25");
    Script("ALTER TABLE items RENAME TO old_items; CREATE TABLE items (id BIGINT, colour TEXT);"
           "INSERT INTO items VALUES (1, 'red')");
    EXPECT_EQ(Run(all, {Value::BigInt(1)}), "1,red");
}

TEST_F(PlanCacheTest, RollingBackASchemaChangeMakesANewPlan)
{
    const std::string all = "SELECT * FROM items WHERE id = ?";
    Script("BEGIN; ALTER TABLE items ADD COLUMN stock BIGINT DEFAULT 7");
    EXPECT_EQ(Run(all, {Value::BigInt(2)}), "2,pear,2.5,7");
    Script("ROLLBACK");
    EXPECT_EQ(Run(all, {Value::BigInt(2)}), "2,pear,2.5");
}

TEST_F(PlanCacheTest, AnotherConnectionsSchemaChangeMakesANewPlan)
{
    const std::string all = "SELECT * FROM items WHERE id = ?";
    EXPECT_EQ(Run(all, {Value::BigInt(3)}), "3,fig,3.75");
    std::unique_ptr<Database> other = database_->Connect().Value();
    Session other_session(*other);
    ASSERT_TRUE(other_session.Run("ALTER TABLE items ADD COLUMN stock BIGINT DEFAULT 7").IsOk());
    EXPECT_EQ(Run(all, {Value::BigInt(3)}), "3,fig,3.75,7");
}

TEST_F(PlanCacheTest, PrivilegesAreCheckedOnEveryRun)
{
    Script("CREATE USER ada WITH PASSWORD 'secret'; GRANT SELECT ON items TO ada");
    std::unique_ptr<Database> connection = database_->Connect().Value();
    Session ada(*connection);
    ada.SetUser("ada");
    ParseCache ada_cache;
    const std::vector<Value> one = {Value::BigInt(1)};
    const auto run = [&](const std::string &sql)
    { return Text(ExecuteOn(ada, sql, one, &ada_cache)); };
    const std::string lookup = "SELECT name FROM items WHERE id = ?";
    EXPECT_EQ(run(lookup), "apple");
    Script("REVOKE SELECT ON items FROM ada");
    EXPECT_EQ(run(lookup), "error: ada may not SELECT from items");
    Script("GRANT SELECT (id) ON items TO ada");
    EXPECT_EQ(run(lookup), "error: ada may not SELECT the column name of items");
    Script("GRANT SELECT ON items TO ada");
    EXPECT_EQ(run(lookup), "apple");
}

TEST_F(PlanCacheTest, AKeptPlanIsCheckedForTheUserWhoRunsIt)
{
    Script("CREATE USER ada WITH PASSWORD 'secret'; CREATE USER bob WITH PASSWORD 'secret';"
           "GRANT SELECT ON items TO ada");
    std::unique_ptr<Database> connection = database_->Connect().Value();
    Session session(*connection);
    ParseCache cache;
    const std::vector<Value> one = {Value::BigInt(1)};
    const std::string lookup = "SELECT name FROM items WHERE id = ?";
    session.SetUser("ada");
    EXPECT_EQ(Text(ExecuteOn(session, lookup, one, &cache)), "apple");
    session.SetUser("bob");
    EXPECT_EQ(Text(ExecuteOn(session, lookup, one, &cache)),
              "error: bob may not SELECT from items");
}

TEST_F(PlanCacheTest, ScriptVariablesKeepStatementsFromKeepingPlans)
{
    const std::string lookup = "SELECT name FROM items WHERE id = ?";
    EXPECT_EQ(Run(lookup, {Value::BigInt(1)}), "apple");
    // A variable called like a column is an error, which a kept plan mustn't hide.
    Script("LET name = 'x'");
    EXPECT_EQ(Run(lookup, {Value::BigInt(1)}), Fresh(lookup, {Value::BigInt(1)}));
    // A variable's value is bound as a constant, so a plan using one isn't kept.
    const std::string dearer = "SELECT id FROM items WHERE price > threshold ORDER BY id";
    Script("LET threshold = 2.0");
    EXPECT_EQ(Run(dearer), "2; 3");
    Script("SET threshold = 3.0");
    EXPECT_EQ(Run(dearer), "3");
    EXPECT_FALSE(Kept(dearer));
}

TEST_F(PlanCacheTest, AnIndexStillServesAKeptPlansLookups)
{
    Script("CREATE INDEX items_price ON items (price)");
    const std::string cheap = "SELECT name FROM items WHERE price < ? ORDER BY price";
    EXPECT_EQ(Run(cheap, {Value::Double(3.0)}), "apple; pear");
    EXPECT_EQ(Run(cheap, {Value::Double(2.0)}), "apple");
    const std::string some = "SELECT name FROM items WHERE id IN (?, ?) ORDER BY id";
    EXPECT_EQ(Run(some, {Value::BigInt(3), Value::BigInt(1)}), "apple; fig");
    EXPECT_EQ(Run(some, {Value::BigInt(2), Value::BigInt(2)}), "pear");
}

// A kept plan's operators keep their vectors between runs (for speed), passing them round, so a
// run may get vectors an earlier run filled: every run must still start from nothing, whatever
// the runs before it found. Each table runs twice, so later runs reuse what earlier ones left.
TEST_F(PlanCacheTest, AKeptAggregateStartsEachRunFromNothing)
{
    const std::string stats =
        "SELECT count(*), min(price), max(price), sum(price) FROM items WHERE id >= ?";
    const std::vector<std::pair<std::int64_t, std::string>> runs = {
        {1, "3,1.25,3.75,7.5"},  {3, "1,3.75,3.75,3.75"}, {2, "2,2.5,3.75,6.25"},
        {9, "0,NULL,NULL,NULL"}, {3, "1,3.75,3.75,3.75"}, {9, "0,NULL,NULL,NULL"},
    };
    for (int pass = 0; pass < 2; ++pass)
    {
        for (const auto &[id, expected] : runs)
        {
            EXPECT_EQ(Run(stats, {Value::BigInt(id)}), expected) << "id >= " << id;
        }
    }
    EXPECT_TRUE(Kept(stats));
}

TEST_F(PlanCacheTest, AKeptGroupByStartsEachRunFromNoGroups)
{
    Script("INSERT INTO items VALUES (4, 'apple', 0.5), (5, 'fig', 1.0)");
    const std::string by_name =
        "SELECT name, count(*), min(price) FROM items WHERE id >= ? GROUP BY name";
    const std::vector<std::pair<std::int64_t, std::string>> runs = {
        {1, "apple,2,0.5; pear,1,2.5; fig,2,1.0"},
        {4, "apple,1,0.5; fig,1,1.0"},
        {6, ""},
        {2, "pear,1,2.5; fig,2,1.0; apple,1,0.5"},
        {5, "fig,1,1.0"},
        {3, "fig,2,1.0; apple,1,0.5"},
    };
    for (int pass = 0; pass < 2; ++pass)
    {
        for (const auto &[id, expected] : runs)
        {
            EXPECT_EQ(Run(by_name, {Value::BigInt(id)}), expected) << "id >= " << id;
        }
    }
    EXPECT_TRUE(Kept(by_name));
}

TEST_F(PlanCacheTest, KeptChangesCountOrReturnTheRowsOfEachRun)
{
    // Without RETURNING a change only counts its rows; with it, it hands them on.
    const std::string raise = "UPDATE items SET price = price + 1 WHERE id <= ?";
    EXPECT_EQ(Run(raise, {Value::BigInt(2)}), "UPDATE 2");
    EXPECT_TRUE(Kept(raise));
    EXPECT_EQ(Run(raise, {Value::BigInt(0)}), "UPDATE 0");
    EXPECT_EQ(Run(raise, {Value::BigInt(3)}), "UPDATE 3");
    const std::string returning =
        "UPDATE items SET price = price * 2 WHERE id >= ? RETURNING id, price";
    EXPECT_EQ(Run(returning, {Value::BigInt(3)}), "3,9.5");
    EXPECT_EQ(Run(returning, {Value::BigInt(1)}), "1,6.5; 2,9.0; 3,19.0");
    EXPECT_EQ(Run(returning, {Value::BigInt(9)}), "");
    const std::string remove = "DELETE FROM items WHERE id >= ? RETURNING name";
    EXPECT_EQ(Run(remove, {Value::BigInt(3)}), "fig");
    EXPECT_EQ(Run(remove, {Value::BigInt(1)}), "apple; pear");
    EXPECT_EQ(Run("SELECT count(*) FROM items"), "0");
}

} // namespace
} // namespace mapsql
