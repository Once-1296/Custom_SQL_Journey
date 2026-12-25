// Runs the expression tests in tests/expressions/*.test; the format is described in
// tests/expressions/README.md. Each case becomes its own test, named <file>__<title>.

#include "binder/expression_binder.h"
#include "common/sql_text.h"
#include "execution/expression_executor.h"
#include "parser/ast.h"
#include "parser/parser.h"
#include "support/golden.h"

#include <gtest/gtest.h>

#include <string>
#include <string_view>

namespace mapsql
{
namespace
{

using test::GoldenCase;

// "TYPE value", with text quoted as an SQL string so spaces and empty text show.
std::string Show(const Value &value)
{
    const std::string type = value.Type().ToString();
    if (!value.IsNull() && value.Type().IsText())
    {
        return type + " " + QuoteSqlString(value.GetBytes());
    }
    return type + " " + value.ToString();
}

// The result of one input line: its value, or the error it gives.
std::string Run(std::string_view line, bool spans)
{
    const Result<SyntaxTree> tree = ParseExpression(line);
    if (!tree.IsOk())
    {
        return "error: " + tree.GetStatus().Message();
    }
    if (tree->HasErrors())
    {
        return "syntax error: " + tree->Diagnostics()[0].message;
    }
    const SyntaxNode *root = nullptr;
    for (const SyntaxNode *child : tree->Root()->ChildNodes())
    {
        if (ast::Expr::classof(child))
        {
            root = child;
        }
    }
    ExpressionBinder binder;
    Result<Value> value = Status(ErrorCode::kInternal, "no expression");
    if (root != nullptr)
    {
        const Result<ExprPtr> bound = binder.Bind(ast::Expr(root));
        if (bound.IsOk())
        {
            ExecutionContext context;
            value = EvaluateConstant(**bound, context);
        }
        else
        {
            value = bound.GetStatus();
        }
    }
    if (value.IsOk())
    {
        return Show(*value);
    }
    const Status &status = value.GetStatus();
    std::string where;
    if (spans && status.Span())
    {
        where =
            " at `" + std::string(line.substr(status.Span()->offset, status.Span()->length)) + "`";
    }
    return "error" + where + ": " + status.Message();
}

std::string Render(const GoldenCase &golden)
{
    std::string out;
    std::string_view input = golden.input;
    while (!input.empty())
    {
        const std::size_t end = input.find('\n');
        const std::string_view line = input.substr(0, end);
        input = end == std::string_view::npos ? std::string_view() : input.substr(end + 1);
        if (!line.empty())
        {
            out += Run(line, golden.HasOption("spans")) + "\n";
        }
    }
    return out;
}

class ExpressionGoldenTest : public testing::TestWithParam<GoldenCase>
{
};

TEST_P(ExpressionGoldenTest, Values)
{
    const GoldenCase &golden = GetParam();
    const testing::ScopedTrace trace(golden.file.c_str(), golden.line, golden.title);
    ASSERT_EQ(golden.problem, "") << "the test case is malformed";
    test::ExpectGolden(golden, Render(golden));
}

INSTANTIATE_TEST_SUITE_P(Files, ExpressionGoldenTest,
                         testing::ValuesIn(test::LoadGoldenCases(MAPSQL_SOURCE_DIR
                                                                 "/tests/expressions")),
                         [](const testing::TestParamInfo<GoldenCase> &case_info)
                         { return case_info.param.name; });

} // namespace
} // namespace mapsql
