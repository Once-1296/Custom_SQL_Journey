// C++ tests for the parser's API and for properties that hold on any input. The grammar itself is
// pinned down by the readable cases in tests/parser/.

#include "parser/parser.h"

#include "support/random.h"
#include "support/tree_checks.h"

#include <gtest/gtest.h>

#include <random>
#include <string>
#include <utility>
#include <vector>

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

std::string Messages(const SyntaxTree &tree)
{
    std::string out;
    for (const Diagnostic &diagnostic : tree.Diagnostics())
    {
        out += diagnostic.message + "\n";
    }
    return out;
}

TEST(ParserTest, LeadingAndTrailingTriviaStayInsideTheRoot)
{
    const SyntaxTree tree = MustParse("  -- note\n SELECT 1; /* done */ ");
    EXPECT_TRUE(test::KeepsTreePromises(tree));
    EXPECT_EQ(Messages(tree), "");
}

TEST(ParserTest, EndedEarlyMeansTheTextRanOutMidStatement)
{
    EXPECT_TRUE(MustParse("SELECT (1").EndedEarly());
    EXPECT_TRUE(MustParse("FOR x IN (SELECT 1) DO SELECT 1;").EndedEarly());
    EXPECT_TRUE(MustParse("INSERT INTO").EndedEarly());
    EXPECT_FALSE(MustParse("SELECT 1").EndedEarly());       // the last ; is optional
    EXPECT_FALSE(MustParse("SELECT 1 FROM;").EndedEarly()); // an error, but not at the end
}

TEST(ParserTest, ParseExpressionRejectsTrailingText)
{
    Result<SyntaxTree> tree = ParseExpression("1 2");
    ASSERT_TRUE(tree.IsOk());
    EXPECT_EQ(Messages(*tree), "expected the end of the expression, found `2`\n");
    EXPECT_TRUE(test::KeepsTreePromises(*tree));
}

TEST(ParserTest, NestingUpToTheLimitParses)
{
    const std::string source = std::string(150, '(') + "1" + std::string(150, ')');
    Result<SyntaxTree> tree = ParseExpression(source);
    ASSERT_TRUE(tree.IsOk());
    EXPECT_EQ(Messages(*tree), "");
}

TEST(ParserTest, NestingPastTheLimitIsOneError)
{
    const std::string source = std::string(300, '(') + "1" + std::string(300, ')');
    Result<SyntaxTree> tree = ParseExpression(source);
    ASSERT_TRUE(tree.IsOk());
    EXPECT_EQ(Messages(*tree), "nested too deeply (the limit is 200 levels)\n");
    EXPECT_TRUE(test::KeepsTreePromises(*tree));
}

TEST(ParserTest, DeeplyNestedBlocksStopAtTheLimitToo)
{
    std::string source;
    for (int i = 0; i < 300; ++i)
    {
        source += "IF x THEN ";
    }
    const SyntaxTree tree = MustParse(source);
    EXPECT_NE(Messages(tree).find("nested too deeply"), std::string::npos);
    EXPECT_TRUE(test::KeepsTreePromises(tree));
}

TEST(ParserTest, VeryLongOperatorChainsDontNest)
{
    // A left-deep chain makes a tree 50,000 levels deep, but neither the parser nor the tree
    // builder recurses along it.
    std::string source = "SELECT a";
    for (int i = 0; i < 50000; ++i)
    {
        source += " OR a";
    }
    const SyntaxTree tree = MustParse(source);
    EXPECT_EQ(Messages(tree), "");
    EXPECT_TRUE(test::KeepsTreePromises(tree));
}

TEST(ParserTest, RandomBytesKeepTheTreePromises)
{
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    std::mt19937_64 rng(seed);
    const std::string interesting = "'\"-/*();,.?:=<>|xX0e_SELECTFROMWHEREIFENDTHENDO \n\t";
    std::uniform_int_distribution<std::size_t> length(0, 60);
    std::uniform_int_distribution<int> choice(0, 9);
    std::uniform_int_distribution<std::size_t> pick(0, interesting.size() - 1);
    std::uniform_int_distribution<int> any_byte(0, 255);
    for (int i = 0; i < 5000; ++i)
    {
        std::string source;
        for (std::size_t n = length(rng); n > 0; --n)
        {
            source += choice(rng) < 8 ? interesting[pick(rng)] : static_cast<char>(any_byte(rng));
        }
        const SyntaxTree tree = MustParse(source);
        ASSERT_TRUE(test::KeepsTreePromises(tree)) << "source: " << source;
    }
}

TEST(ParserTest, RandomTokenSequencesKeepTheTreePromises)
{
    // Words and symbols from the grammar in random order reach far more of the parser, including
    // its error recovery, than random bytes do.
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    std::mt19937_64 rng(seed);
    const std::vector<std::string> words = {
        "SELECT",  "FROM",   "WHERE",   "GROUP", "BY",     "ORDER",   "LIMIT",   "INSERT",
        "INTO",    "VALUES", "UPDATE",  "SET",   "DELETE", "CREATE",  "TABLE",   "DROP",
        "ALTER",   "INDEX",  "VIEW",    "BEGIN", "COMMIT", "IF",      "THEN",    "ELSE",
        "ELSEIF",  "END",    "WHILE",   "FOR",   "IN",     "DO",      "TO",      "LET",
        "RETURN",  "TRY",    "CATCH",   "CASE",  "WHEN",   "AND",     "OR",      "NOT",
        "IS",      "NULL",   "BETWEEN", "LIKE",  "EXISTS", "JOIN",    "ON",      "USING",
        "AS",      "WITH",   "UNION",   "GRANT", "SHOW",   "EXPLAIN", "PRIMARY", "KEY",
        "DEFAULT", "CHECK",  "a",       "t",     "1",      "'s'",     "?",       "(",
        ")",       ",",      ";",       ".",     "*",      "+",       "-",       "=",
        "<",       "::",     "**",
    };
    std::uniform_int_distribution<std::size_t> pick(0, words.size() - 1);
    std::uniform_int_distribution<int> length(0, 40);
    for (int i = 0; i < 5000; ++i)
    {
        std::string source;
        for (int n = length(rng); n > 0; --n)
        {
            source += words[pick(rng)] + " ";
        }
        const SyntaxTree tree = MustParse(source);
        ASSERT_TRUE(test::KeepsTreePromises(tree)) << "source: " << source;
    }
}

} // namespace
} // namespace mapsql
