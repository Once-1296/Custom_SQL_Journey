#include "parser/syntax_tree.h"

#include "parser/parser.h"
#include "support/expect_assert.h"

#include <gtest/gtest.h>

#include <set>
#include <string_view>
#include <utility>

namespace mapsql
{
namespace
{

SyntaxTree MustParse(std::string_view source)
{
    Result<SyntaxTree> tree = ParseScript(source);
    EXPECT_TRUE(tree.IsOk()) << tree.GetStatus();
    return std::move(tree).Value();
}

TEST(SyntaxTreeTest, EveryNodeKindHasADistinctName)
{
    std::set<std::string_view> names;
    for (int i = 0; i < kNodeKindCount; ++i)
    {
        const std::string_view name = NodeKindName(static_cast<NodeKind>(i));
        EXPECT_NE(name, "unknown") << "kind " << i;
        EXPECT_TRUE(names.insert(name).second) << "two kinds are called " << name;
    }
}

TEST(GreenBuilderTest, NodesAreAsWideAsTheirChildren)
{
    Arena arena;
    GreenBuilder builder(arena);
    builder.StartNode(NodeKind::kScript);
    builder.StartNode(NodeKind::kNameRef);
    builder.AddToken(TokenKind::kName, "abc");
    builder.FinishNode();
    builder.AddToken(TokenKind::kWhitespace, "  ");
    builder.FinishNode();
    const GreenNode *root = builder.Finish();
    EXPECT_EQ(root->kind, NodeKind::kScript);
    EXPECT_EQ(root->width, 5u);
    ASSERT_EQ(root->child_count, 2u);
    EXPECT_EQ(root->children[0].node->width, 3u);
    EXPECT_EQ(root->children[1].token->text, "  ");
}

TEST(GreenBuilderTest, ACheckpointWrapsWhatWasAddedAfterIt)
{
    // a + b: `a` is built first, then wrapped into a binary expression.
    Arena arena;
    GreenBuilder builder(arena);
    builder.StartNode(NodeKind::kScript);
    const GreenBuilder::Checkpoint checkpoint = builder.MakeCheckpoint();
    builder.StartNode(NodeKind::kNameRef);
    builder.AddToken(TokenKind::kName, "a");
    builder.FinishNode();
    builder.StartNodeAt(checkpoint, NodeKind::kBinaryExpr);
    builder.AddToken(TokenKind::kPlus, "+");
    builder.StartNode(NodeKind::kNameRef);
    builder.AddToken(TokenKind::kName, "b");
    builder.FinishNode();
    builder.FinishNode();
    builder.FinishNode();
    const GreenNode *root = builder.Finish();
    ASSERT_EQ(root->child_count, 1u);
    const GreenNode *binary = root->children[0].node;
    ASSERT_NE(binary, nullptr);
    EXPECT_EQ(binary->kind, NodeKind::kBinaryExpr);
    ASSERT_EQ(binary->child_count, 3u);
    EXPECT_EQ(binary->children[0].node->kind, NodeKind::kNameRef);
    EXPECT_EQ(binary->children[1].token->kind, TokenKind::kPlus);
}

// Tokens keep their kind and text, in order; identical ones are separate objects (3.0 stopped
// sharing them, which cost a hash table lookup per token).
TEST(GreenBuilderTest, TokensKeepTheirKindAndTextInOrder)
{
    Arena arena;
    GreenBuilder builder(arena);
    builder.StartNode(NodeKind::kScript);
    builder.AddToken(TokenKind::kComma, ",");
    builder.AddToken(TokenKind::kComma, ",");
    builder.AddToken(TokenKind::kName, ",x");
    builder.FinishNode();
    const GreenNode *root = builder.Finish();
    ASSERT_EQ(root->child_count, 3u);
    EXPECT_EQ(root->children[0].token->kind, TokenKind::kComma);
    EXPECT_EQ(root->children[1].token->text, ",");
    EXPECT_EQ(root->children[2].token->kind, TokenKind::kName);
    EXPECT_EQ(root->children[2].token->text, ",x");
    EXPECT_EQ(root->width, 4u);
}

TEST(GreenBuilderDeathTest, FinishNeedsEveryNodeClosed)
{
    Arena arena;
    GreenBuilder builder(arena);
    builder.StartNode(NodeKind::kScript);
    MAPSQL_EXPECT_ASSERT_FAILURE(static_cast<void>(builder.Finish()));
}

TEST(GreenBuilderDeathTest, FinishNodeNeedsAnOpenNode)
{
    Arena arena;
    GreenBuilder builder(arena);
    MAPSQL_EXPECT_ASSERT_FAILURE(builder.FinishNode());
}

TEST(SyntaxTreeTest, RedNodesKnowTheirPositionAndParent)
{
    const SyntaxTree tree = MustParse("SELECT abc");
    const SyntaxNode *root = tree.Root();
    EXPECT_EQ(root->Span(), (SourceSpan{0, 10}));
    const SyntaxNode *statement = root->NthChildNode(0);
    ASSERT_NE(statement, nullptr);
    EXPECT_EQ(statement->Parent(), root);
    // query-stmt > query > select-core > select-item > name-ref > name > token
    const SyntaxNode *core = statement->NthChildNode(0)->NthChildNode(0);
    ASSERT_EQ(core->Kind(), NodeKind::kSelectCore);
    const SyntaxNode *name =
        core->ChildOfKind(NodeKind::kSelectItem)->NthChildNode(0)->NthChildNode(0);
    ASSERT_EQ(name->Kind(), NodeKind::kName);
    EXPECT_EQ(name->Span(), (SourceSpan{7, 3}));
    EXPECT_EQ(name->Text(), "abc");
    EXPECT_EQ(name->FirstChildToken()->Parent(), name);
}

TEST(SyntaxTreeTest, ChildHelpersFindNodesAndTokens)
{
    const SyntaxTree tree = MustParse("SELECT a, b FROM t");
    const SyntaxNode *core = tree.Root()->NthChildNode(0)->NthChildNode(0)->NthChildNode(0);
    ASSERT_EQ(core->Kind(), NodeKind::kSelectCore);
    EXPECT_EQ(core->ChildrenOfKind(NodeKind::kSelectItem).size(), 2u);
    EXPECT_NE(core->ChildOfKind(NodeKind::kFromClause), nullptr);
    EXPECT_EQ(core->ChildOfKind(NodeKind::kWhereClause), nullptr);
    EXPECT_NE(core->TokenOfKind(TokenKind::kComma), nullptr);
    EXPECT_EQ(core->FirstChildToken()->Kind(), TokenKind::kKwSelect);
    EXPECT_EQ(core->NthChildNode(2)->Kind(), NodeKind::kFromClause);
    EXPECT_EQ(core->NthChildNode(3), nullptr);
}

TEST(SyntaxTreeTest, DumpTreeShowsTriviaOnRequest)
{
    const SyntaxTree tree = MustParse("SELECT 1 -- one");
    const std::string with_trivia = DumpTree(tree.Root(), true);
    EXPECT_NE(with_trivia.find("whitespace ·"), std::string::npos);
    EXPECT_NE(with_trivia.find("line-comment -- one"), std::string::npos);
    EXPECT_EQ(DumpTree(tree.Root()).find("line-comment"), std::string::npos);
}

TEST(SyntaxTreeTest, AMovedTreeKeepsItsNodes)
{
    SyntaxTree tree = MustParse("SELECT 42");
    const SyntaxNode *root = tree.Root();
    const SyntaxTree moved(std::move(tree));
    EXPECT_EQ(moved.Root(), root);
    EXPECT_EQ(moved.Root()->Text(), "SELECT 42");
    EXPECT_EQ(moved.Source(), "SELECT 42");
}

} // namespace
} // namespace mapsql
