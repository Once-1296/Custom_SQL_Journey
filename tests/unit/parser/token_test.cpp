#include "parser/token.h"

#include <gtest/gtest.h>

#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <string_view>

namespace mapsql
{
namespace
{

TokenKind KindAt(int index)
{
    return static_cast<TokenKind>(index);
}

std::string MixedCase(std::string_view word)
{
    std::string mixed(word);
    for (std::size_t i = 0; i < mixed.size(); i += 2)
    {
        mixed[i] = static_cast<char>(mixed[i] - 'A' + 'a');
    }
    return mixed; // "SELECT" -> "sElEcT"
}

TEST(TokenTest, EveryKindHasADistinctName)
{
    std::set<std::string_view> names;
    for (int i = 0; i < kTokenKindCount; ++i)
    {
        const std::string_view name = TokenKindName(KindAt(i));
        EXPECT_NE(name, "unknown") << "kind " << i;
        EXPECT_TRUE(names.insert(name).second) << "two kinds are called \"" << name << '"';
    }
}

TEST(TokenTest, KindsAreTriviaPunctuatorsKeywordsOrOther)
{
    int trivia = 0;
    int punctuators = 0;
    int keywords = 0;
    for (int i = 0; i < kTokenKindCount; ++i)
    {
        const TokenKind kind = KindAt(i);
        const int classes = int{IsTrivia(kind)} + int{IsPunctuator(kind)} + int{IsKeyword(kind)};
        EXPECT_LE(classes, 1) << TokenKindName(kind) << " is in more than one class";
        trivia += int{IsTrivia(kind)};
        punctuators += int{IsPunctuator(kind)};
        keywords += int{IsKeyword(kind)};
    }
    EXPECT_EQ(trivia, 3);       // whitespace, line comments, block comments
    EXPECT_EQ(punctuators, 25); // the operators and punctuation in the spec
    EXPECT_EQ(keywords, 61);    // the reserved keywords in the spec
}

TEST(TokenTest, KeywordsAreFoundInAnyLetterCase)
{
    for (int i = 0; i < kTokenKindCount; ++i)
    {
        const TokenKind kind = KindAt(i);
        if (!IsKeyword(kind))
        {
            continue;
        }
        const std::string upper(TokenKindName(kind));
        EXPECT_EQ(LookupKeyword(upper), kind) << upper;
        EXPECT_EQ(LookupKeyword(FoldName(upper)), kind) << FoldName(upper);
        EXPECT_EQ(LookupKeyword(MixedCase(upper)), kind) << MixedCase(upper);
    }
}

TEST(TokenTest, OtherWordsAreNotKeywords)
{
    for (const std::string_view word :
         {"users", "key", "layout", "if", "selects", "selec", "select_", "constraints", ""})
    {
        EXPECT_EQ(LookupKeyword(word), std::nullopt) << '"' << word << '"';
    }
    EXPECT_EQ(LookupKeyword(std::string(300, 'a')), std::nullopt);
}

TEST(TokenTest, TheKeywordListMatchesTheSpec)
{
    // docs/reference/lexical-structure.md lists the reserved keywords in a ```text block under
    // "## Keywords"; the lexer's table must hold exactly those words.
    std::ifstream docs(MAPSQL_SOURCE_DIR "/docs/reference/lexical-structure.md");
    ASSERT_TRUE(docs.is_open()) << "can't read the spec";
    std::set<std::string> in_spec;
    std::string line;
    bool in_section = false;
    bool in_block = false;
    while (std::getline(docs, line))
    {
        if (line.starts_with("## "))
        {
            in_section = line == "## Keywords";
        }
        else if (in_section && line.starts_with("```"))
        {
            if (in_block)
            {
                break;
            }
            in_block = true;
        }
        else if (in_block)
        {
            std::istringstream words(line);
            for (std::string word; words >> word;)
            {
                in_spec.insert(word);
            }
        }
    }
    std::set<std::string> in_lexer;
    for (int i = 0; i < kTokenKindCount; ++i)
    {
        if (IsKeyword(KindAt(i)))
        {
            in_lexer.insert(std::string(TokenKindName(KindAt(i))));
        }
    }
    EXPECT_EQ(in_spec.size(), 61u);
    EXPECT_EQ(in_lexer, in_spec);
}

TEST(TokenTest, FoldNameLowercasesOnlyAsciiLetters)
{
    EXPECT_EQ(FoldName("Users_1"), "users_1");
    EXPECT_EQ(FoldName("ÉCOLE"), "École"); // ÉCOLE: the non-ASCII É is left alone
}

TEST(TokenTest, UnquoteNameReadsDoubledQuotesAsOne)
{
    EXPECT_EQ(UnquoteName(R"("Users")"), "Users");
    EXPECT_EQ(UnquoteName(R"("say ""hi""")"), R"(say "hi")");
    EXPECT_EQ(UnquoteName(R"("""")"), R"(")");
}

TEST(TokenTest, UnquoteStringReadsDoubledQuotesAsOne)
{
    EXPECT_EQ(UnquoteString("'it''s'"), "it's");
    EXPECT_EQ(UnquoteString("''"), "");
    EXPECT_EQ(UnquoteString("''''"), "'");
}

TEST(TokenTest, UnquotingToleratesAMissingClosingQuote)
{
    EXPECT_EQ(UnquoteString("'abc"), "abc");
    EXPECT_EQ(UnquoteString("'a''"), "a'"); // '' is a quote inside the string, not its end
    EXPECT_EQ(UnquoteName("\"abc"), "abc");
}

TEST(TokenTest, DecodeBlobReadsPairsOfHexDigits)
{
    EXPECT_EQ(DecodeBlob("X'CAFE'"), "\xCA\xFE");
    EXPECT_EQ(DecodeBlob("x'00ff'"), std::string("\x00\xFF", 2));
    EXPECT_EQ(DecodeBlob("X''"), "");
    EXPECT_EQ(DecodeBlob("X'ABC'"), "\xAB"); // best effort: the unpaired digit is dropped
}

} // namespace
} // namespace mapsql
