// Runs the readable parser tests in tests/parser/*.test; the format is described in
// tests/parser/README.md. Each case becomes its own test, named <file>__<title>.

#include "common/source_text.h"
#include "parser/ast.h"
#include "parser/parser.h"
#include "support/golden.h"
#include "support/tree_checks.h"

#include <gtest/gtest.h>

#include <string>

namespace mapsql
{
namespace
{

using test::GoldenCase;

// The first expression under the root of an expression parse, or null.
const SyntaxNode *RootExpression(const SyntaxTree &tree)
{
    for (const SyntaxNode *child : tree.Root()->ChildNodes())
    {
        if (ast::Expr::classof(child))
        {
            return child;
        }
    }
    return nullptr;
}

std::string Render(const SyntaxTree &tree, bool expression)
{
    std::string out =
        expression ? ast::Parenthesize(RootExpression(tree)) + "\n" : DumpTree(tree.Root());
    const LineIndex lines(tree.Source());
    for (const Diagnostic &diagnostic : tree.Diagnostics())
    {
        out += "! " + test::DescribeSpan(lines, diagnostic.span) + " " + diagnostic.message + "\n";
    }
    return out;
}

class ParserGoldenTest : public testing::TestWithParam<GoldenCase>
{
};

TEST_P(ParserGoldenTest, Tree)
{
    const GoldenCase &golden = GetParam();
    const testing::ScopedTrace trace(golden.file.c_str(), golden.line, golden.title);
    ASSERT_EQ(golden.problem, "") << "the test case is malformed";
    const bool expression = golden.HasOption("expr");
    const Result<SyntaxTree> tree =
        expression ? ParseExpression(golden.input) : ParseScript(golden.input);
    ASSERT_TRUE(tree.IsOk()) << tree.GetStatus();
    EXPECT_TRUE(test::KeepsTreePromises(*tree));
    EXPECT_EQ(Render(*tree, expression), golden.expected);
}

INSTANTIATE_TEST_SUITE_P(Files, ParserGoldenTest,
                         testing::ValuesIn(test::LoadGoldenCases(MAPSQL_SOURCE_DIR
                                                                 "/tests/parser")),
                         [](const testing::TestParamInfo<GoldenCase> &case_info)
                         { return case_info.param.name; });

} // namespace
} // namespace mapsql
