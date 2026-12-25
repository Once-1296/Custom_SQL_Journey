#include "engine/parameters.h"

#include "engine/session.h"
#include "parser/ast.h"
#include "parser/parser.h"

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <vector>

namespace mapsql
{
namespace
{

// The number each parameter of a statement gets, in the order they're written, as "text=N".
std::string Numbers(const std::string &sql)
{
    const Result<SyntaxTree> tree = ParseScript(sql);
    const SyntaxNode *statement = ast::Script(tree->Root()).Statements()[0];
    const Result<StatementParameters> parameters = NumberParameters(statement);
    if (!parameters.IsOk())
    {
        return "error: " + parameters.GetStatus().Message();
    }
    std::string text;
    for (const auto &[offset, number] : parameters->number_at)
    {
        std::size_t end = offset + 1;
        while (end < sql.size() &&
               (std::isalnum(static_cast<unsigned char>(sql[end])) || sql[end] == '_'))
        {
            ++end;
        }
        text += (text.empty() ? "" : " ") + sql.substr(offset, end - offset) + "=" +
                std::to_string(number);
    }
    return text + " (" + std::to_string(parameters->Count()) + ")";
}

TEST(NumberParametersTest, NumbersParametersAsSqliteDoes)
{
    EXPECT_EQ(Numbers("SELECT ?, ?, ?"), "?=1 ?=2 ?=3 (3)");
    EXPECT_EQ(Numbers("SELECT ?5, ?, ?2"), "?5=5 ?=6 ?2=2 (6)");
    EXPECT_EQ(Numbers("SELECT :a, ?, :b, :a"), ":a=1 ?=2 :b=3 :a=1 (3)");
    EXPECT_EQ(Numbers("SELECT :Region, :region"), ":Region=1 :region=2 (2)");
    EXPECT_EQ(Numbers("SELECT 1"), " (0)");
}

TEST(NumberParametersTest, NumbersMustBeInRange)
{
    EXPECT_EQ(Numbers("SELECT ?0"), "error: parameter numbers run from 1 to 65535, not 0");
    EXPECT_EQ(Numbers("SELECT ?65536"), "error: parameter numbers run from 1 to 65535, not 65536");
}

TEST(NumberParametersTest, FindsNamedParameters)
{
    const Result<SyntaxTree> tree = ParseScript("SELECT :x, ?, :y");
    const Result<StatementParameters> parameters =
        NumberParameters(ast::Script(tree->Root()).Statements()[0]);
    ASSERT_TRUE(parameters.IsOk());
    EXPECT_EQ(parameters->Find(":y"), 3u);
    EXPECT_EQ(parameters->Find(":x"), 1u);
    EXPECT_EQ(parameters->Find(":z"), 0u);
    EXPECT_EQ(parameters->names, (std::vector<std::string>{":x", "", ":y"}));
}

// Runs a statement with parameter values (by number), returning its rows as text.
std::string RunWith(Session &session, const std::string &sql, std::vector<Value> values)
{
    const Result<SyntaxTree> tree = ParseScript(sql);
    const SyntaxNode *statement = ast::Script(tree->Root()).Statements()[0];
    Result<StatementParameters> parameters = NumberParameters(statement);
    parameters->values = std::move(values);
    std::string text;
    const Status status = session.Execute(
        statement,
        [&](const StatementResult &result)
        {
            for (const std::vector<Value> &row : result.rows)
            {
                for (const Value &value : row)
                {
                    text += value.Type().ToString() + " " + value.ToString() + "; ";
                }
            }
        },
        &*parameters);
    return status.IsOk() ? text : "error: " + status.Message();
}

TEST(SessionParametersTest, ParametersBindAsConstantsOfTheirValues)
{
    std::unique_ptr<Database> database = Database::InMemory().Value();
    Session session(*database);
    ASSERT_TRUE(session.Run("CREATE TABLE t (id BIGINT, name TEXT)").IsOk());
    EXPECT_EQ(RunWith(session, "INSERT INTO t VALUES (?, :name), (?, :name)",
                      {Value::BigInt(1), Value::Text("ada"), Value::BigInt(2)}),
              "");
    EXPECT_EQ(RunWith(session, "SELECT id + ?1 * 10, name FROM t WHERE id = ?2",
                      {Value::BigInt(5), Value::BigInt(2)}),
              "BIGINT 52; TEXT ada; ");
    // Unbound parameters are NULL.
    EXPECT_EQ(RunWith(session, "SELECT ? IS NULL, coalesce(?, 'none')", {}),
              "BOOLEAN TRUE; TEXT none; ");
    // Types are checked against the values given.
    EXPECT_EQ(RunWith(session, "SELECT ? + 1", {Value::Text("x")}),
              "error: `+` can't combine TEXT and BIGINT; it needs numbers");
    // Outside a prepared statement, parameters are an error.
    EXPECT_EQ(session.Run("SELECT ?").GetStatus().Message(),
              "parameters such as `?` need a prepared statement (mapsql_prepare in the C API), "
              "which gives them values");
}

} // namespace
} // namespace mapsql
