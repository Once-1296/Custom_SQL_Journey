#include "parser/ast.h"

#include "common/casting.h"
#include "parser/parser.h"

#include <gtest/gtest.h>

#include <string>
#include <utility>
#include <vector>

namespace mapsql
{
namespace
{

// Keeps a parsed tree alive alongside the first statement's node.
struct Parsed
{
    SyntaxTree tree;
    const SyntaxNode *statement;
};

Parsed ParseOne(std::string_view source)
{
    Result<SyntaxTree> result = ParseScript(source);
    EXPECT_TRUE(result.IsOk()) << result.GetStatus();
    SyntaxTree tree = std::move(result).Value();
    EXPECT_TRUE(tree.Diagnostics().empty()) << tree.Diagnostics()[0].message;
    const std::vector<const SyntaxNode *> statements = ast::Script(tree.Root()).Statements();
    EXPECT_EQ(statements.size(), 1u);
    const SyntaxNode *statement = statements.empty() ? nullptr : statements[0];
    return {std::move(tree), statement};
}

ast::SelectCore FirstCore(const Parsed &parsed)
{
    const ast::Query query(parsed.statement->ChildOfKind(NodeKind::kQuery));
    return ast::SelectCore(query.Body());
}

std::string Values(const std::vector<ast::Name> &names)
{
    std::string out;
    for (const ast::Name &name : names)
    {
        out += (out.empty() ? "" : ".") + name.Value();
    }
    return out;
}

TEST(AstTest, NamesFoldUnlessQuoted)
{
    const Parsed parsed = ParseOne("SELECT Total, \"Total\" FROM t");
    const std::vector<ast::SelectItem> items = FirstCore(parsed).Items();
    ASSERT_EQ(items.size(), 2u);
    const ast::NameRef first(items[0].Expr()->Syntax());
    const ast::NameRef second(items[1].Expr()->Syntax());
    EXPECT_EQ(Values(first.Parts()), "total");
    EXPECT_FALSE(first.Parts()[0].IsQuoted());
    EXPECT_EQ(Values(second.Parts()), "Total");
    EXPECT_TRUE(second.Parts()[0].IsQuoted());
}

TEST(AstTest, SelectCoreExposesItsClauses)
{
    const Parsed parsed =
        ParseOne("SELECT DISTINCT o.id, count(*) AS n FROM orders o WHERE o.amount > 10 "
                 "GROUP BY o.id HAVING count(*) > 1 ORDER BY n DESC NULLS FIRST LIMIT 5");
    const ast::SelectCore core = FirstCore(parsed);
    EXPECT_TRUE(core.IsDistinct());
    ASSERT_EQ(core.Items().size(), 2u);
    EXPECT_EQ(core.Items()[1].Alias()->Value(), "n");
    ASSERT_EQ(core.From().size(), 1u);
    EXPECT_EQ(core.From()[0]->Kind(), NodeKind::kTableRef);
    EXPECT_EQ(ast::Parenthesize(core.Where()->Syntax()), "(o.amount > 10)");
    ASSERT_EQ(core.GroupBy().size(), 1u);
    EXPECT_EQ(ast::Parenthesize(core.Having()->Syntax()), "(count(*) > 1)");

    const ast::Query query(parsed.statement->ChildOfKind(NodeKind::kQuery));
    ASSERT_EQ(query.OrderBy().size(), 1u);
    EXPECT_TRUE(query.OrderBy()[0].IsDescending());
    EXPECT_EQ(query.OrderBy()[0].NullsFirst(), true);
    EXPECT_EQ(ast::Parenthesize(query.Limit()->Syntax()), "5");
    EXPECT_FALSE(query.Offset());
    EXPECT_FALSE(query.HasWith());
}

TEST(AstTest, WildcardItems)
{
    const Parsed parsed = ParseOne("SELECT *, t.* FROM t");
    const std::vector<ast::SelectItem> items = FirstCore(parsed).Items();
    ASSERT_EQ(items.size(), 2u);
    EXPECT_TRUE(items[0].IsWildcard());
    EXPECT_FALSE(items[0].WildcardTable());
    EXPECT_TRUE(items[1].IsWildcard());
    EXPECT_EQ(items[1].WildcardTable()->Value(), "t");
}

TEST(AstTest, ExpressionViewsWorkWithIsaAndCast)
{
    Result<SyntaxTree> tree = ParseExpression("price * 2 BETWEEN 1 AND 10");
    ASSERT_TRUE(tree.IsOk());
    const SyntaxNode *root = tree->Root()->NthChildNode(0);
    EXPECT_TRUE(isa<ast::BetweenExpr>(root));
    EXPECT_TRUE(isa<ast::Expr>(root));
    EXPECT_FALSE(isa<ast::BinaryExpr>(root));
    const std::optional<ast::BetweenExpr> between = ast::BetweenExpr::Cast(root);
    ASSERT_TRUE(between);
    EXPECT_FALSE(between->IsNegated());
    EXPECT_EQ(ast::Parenthesize(between->Operand()->Syntax()), "(price * 2)");
    EXPECT_EQ(ast::Parenthesize(between->Low()->Syntax()), "1");
    EXPECT_EQ(ast::Parenthesize(between->High()->Syntax()), "10");
    EXPECT_FALSE(ast::BinaryExpr::Cast(root));
}

TEST(AstTest, PredicateViews)
{
    Result<SyntaxTree> tree =
        ParseExpression("a NOT IN (1, 2) AND b LIKE 'x%' ESCAPE '!' AND c IS NOT DISTINCT FROM d");
    ASSERT_TRUE(tree.IsOk());
    // ((in AND like) AND is)
    const ast::BinaryExpr outer(tree->Root()->NthChildNode(0));
    const ast::BinaryExpr inner(outer.Lhs()->Syntax());
    const ast::InExpr in(inner.Lhs()->Syntax());
    EXPECT_TRUE(in.IsNegated());
    EXPECT_EQ(in.List().size(), 2u);
    EXPECT_FALSE(in.Subquery());
    const ast::LikeExpr like(inner.Rhs()->Syntax());
    EXPECT_EQ(ast::Parenthesize(like.Pattern()->Syntax()), "'x%'");
    EXPECT_EQ(ast::Parenthesize(like.Escape()->Syntax()), "'!'");
    const ast::IsExpr is(outer.Rhs()->Syntax());
    EXPECT_TRUE(is.IsNegated());
    EXPECT_EQ(is.GetTest(), ast::IsExpr::Test::kDistinctFrom);
    EXPECT_EQ(ast::Parenthesize(is.Other()->Syntax()), "d");
}

TEST(AstTest, AnInListIsntASubqueryEvenWhenTheOperandIsOne)
{
    Result<SyntaxTree> list = ParseExpression("(SELECT 1) IN (9)");
    ASSERT_TRUE(list.IsOk());
    const ast::InExpr in_list(list->Root()->NthChildNode(0));
    EXPECT_FALSE(in_list.Subquery());
    EXPECT_EQ(in_list.List().size(), 1u);

    Result<SyntaxTree> subquery = ParseExpression("(SELECT 1) IN (SELECT 2)");
    ASSERT_TRUE(subquery.IsOk());
    const ast::InExpr in_subquery(subquery->Root()->NthChildNode(0));
    ASSERT_TRUE(in_subquery.Subquery());
    EXPECT_EQ(in_subquery.Subquery()->Text(), "SELECT 2");
}

TEST(AstTest, CallsCastsAndCase)
{
    Result<SyntaxTree> tree = ParseExpression(
        "CASE WHEN COUNT(DISTINCT x) > 0 THEN CAST(y AS DECIMAL(10, 2)) ELSE z::INT END");
    ASSERT_TRUE(tree.IsOk());
    const ast::CaseExpr case_expr(tree->Root()->NthChildNode(0));
    EXPECT_FALSE(case_expr.Operand());
    ASSERT_EQ(case_expr.Whens().size(), 1u);
    const ast::BinaryExpr condition(case_expr.Whens()[0].Condition()->Syntax());
    const ast::CallExpr call(condition.Lhs()->Syntax());
    EXPECT_EQ(Values(call.NameParts()), "count");
    EXPECT_TRUE(call.IsDistinct());
    EXPECT_FALSE(call.IsStar());
    EXPECT_EQ(call.Arguments().size(), 1u);
    const ast::CastExpr cast(case_expr.Whens()[0].Result()->Syntax());
    EXPECT_FALSE(cast.IsShorthand());
    EXPECT_EQ(cast.Type()->BaseName()->Value(), "decimal");
    EXPECT_EQ(cast.Type()->Arguments(), (std::vector<std::string_view>{"10", "2"}));
    const ast::CastExpr shorthand(case_expr.Else()->Syntax());
    EXPECT_TRUE(shorthand.IsShorthand());
}

TEST(AstTest, CreateTableView)
{
    const Parsed parsed = ParseOne("CREATE TABLE IF NOT EXISTS Orders (id BIGINT PRIMARY KEY, "
                                   "note VARCHAR(20) NOT NULL, UNIQUE (note)) "
                                   "WITH LAYOUT '{\"layout\": \"column\"}'");
    const ast::CreateTableStmt create(parsed.statement);
    EXPECT_TRUE(create.IfNotExists());
    EXPECT_EQ(Values(create.Table()->Parts()), "orders");
    const std::vector<ast::ColumnDef> columns = create.Columns();
    ASSERT_EQ(columns.size(), 2u);
    EXPECT_EQ(columns[0].Name()->Value(), "id");
    EXPECT_EQ(columns[0].Type()->BaseName()->Value(), "bigint");
    ASSERT_EQ(columns[0].Constraints().size(), 1u);
    EXPECT_EQ(columns[0].Constraints()[0]->Kind(), NodeKind::kPrimaryKeyConstraint);
    EXPECT_EQ(columns[1].Type()->Arguments(), (std::vector<std::string_view>{"20"}));
    ASSERT_EQ(create.Constraints().size(), 1u);
    EXPECT_EQ(create.Constraints()[0]->Kind(), NodeKind::kUniqueConstraint);
    EXPECT_EQ(create.Layout()->LayoutText(), "{\"layout\": \"column\"}");
    EXPECT_FALSE(create.Layout()->BuiltIn());
}

TEST(AstTest, BuiltInLayouts)
{
    const Parsed parsed = ParseOne("CREATE TABLE t (a INT) USING COLUMN");
    const ast::CreateTableStmt create(parsed.statement);
    EXPECT_EQ(create.Layout()->BuiltIn()->Value(), "column");
    EXPECT_FALSE(create.Layout()->LayoutText());
}

TEST(AstTest, InsertUpdateAndDeleteViews)
{
    const Parsed insert = ParseOne("INSERT INTO t (a, b) VALUES (1, 2)");
    const ast::InsertStmt insert_view(insert.statement);
    EXPECT_EQ(Values(insert_view.Table()->Parts()), "t");
    EXPECT_EQ(Values(insert_view.Columns()), "a.b");
    EXPECT_TRUE(insert_view.Query());
    EXPECT_FALSE(insert_view.IsDefaultValues());

    const Parsed defaults = ParseOne("INSERT INTO t DEFAULT VALUES");
    EXPECT_TRUE(ast::InsertStmt(defaults.statement).IsDefaultValues());
    EXPECT_FALSE(ast::InsertStmt(defaults.statement).Query());

    const Parsed update = ParseOne("UPDATE t SET a = a + 1, b = 0 WHERE c");
    const ast::UpdateStmt update_view(update.statement);
    ASSERT_EQ(update_view.Assignments().size(), 2u);
    EXPECT_EQ(update_view.Assignments()[0].Column()->Value(), "a");
    EXPECT_EQ(ast::Parenthesize(update_view.Assignments()[0].Value()->Syntax()), "(a + 1)");
    EXPECT_EQ(ast::Parenthesize(update_view.Where()->Syntax()), "c");

    const Parsed remove = ParseOne("DELETE FROM t");
    EXPECT_FALSE(ast::DeleteStmt(remove.statement).Where());
}

TEST(AstTest, MissingPartsAreAbsentAfterAnError)
{
    Result<SyntaxTree> tree = ParseExpression("1 +");
    ASSERT_TRUE(tree.IsOk());
    const ast::BinaryExpr binary(tree->Root()->NthChildNode(0));
    EXPECT_TRUE(binary.Lhs());
    EXPECT_FALSE(binary.Rhs());
}

} // namespace
} // namespace mapsql
