// C++ tests for the lexer's API and for properties that hold on any input. Token-by-token
// behavior is specified in the readable files in tests/lexer/.

#include "parser/lexer.h"

#include "support/lexer_checks.h"
#include "support/random.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace mapsql
{
namespace
{

LexedSource LexOrDie(std::string_view source)
{
    Result<LexedSource> lexed = Lex(source);
    if (!lexed.IsOk())
    {
        ADD_FAILURE() << lexed.GetStatus();
        return {};
    }
    return std::move(lexed).Value();
}

// The kinds of the tokens, leaving out whitespace and the end of input.
std::vector<TokenKind> KindsOf(const LexedSource &lexed)
{
    std::vector<TokenKind> kinds;
    for (const Token &token : lexed.tokens)
    {
        if (token.kind != TokenKind::kWhitespace && token.kind != TokenKind::kEndOfInput)
        {
            kinds.push_back(token.kind);
        }
    }
    return kinds;
}

// Shows arbitrary bytes readably in a failure message.
std::string Printable(std::string_view bytes)
{
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out = "\"";
    for (const char c : bytes)
    {
        const auto byte = static_cast<unsigned char>(c);
        if (byte >= 0x20 && byte < 0x7F && byte != '\\' && byte != '"')
        {
            out += c;
        }
        else
        {
            out += "\\x";
            out += kHex[byte >> 4];
            out += kHex[byte & 0xFu];
        }
    }
    return out + "\"";
}

TEST(LexerTest, EmptyInputGivesOnlyTheEndOfInput)
{
    const LexedSource lexed = LexOrDie("");
    EXPECT_EQ(lexed.tokens, (std::vector<Token>{{TokenKind::kEndOfInput, {0, 0}}}));
    EXPECT_TRUE(lexed.diagnostics.empty());
}

TEST(LexerTest, TokensRecordWhereTheyAreInTheSource)
{
    const LexedSource lexed = LexOrDie("SELECT x;");
    const std::vector<Token> expected = {
        {TokenKind::kKwSelect, {0, 6}},   {TokenKind::kWhitespace, {6, 1}},
        {TokenKind::kName, {7, 1}},       {TokenKind::kSemicolon, {8, 1}},
        {TokenKind::kEndOfInput, {9, 0}},
    };
    EXPECT_EQ(lexed.tokens, expected);
}

TEST(LexerTest, DiagnosticsComeInSourceOrder)
{
    // The string is only known to be unterminated at the end, after the invalid byte inside it
    // was reported, yet the unterminated-string diagnostic points earlier and comes first.
    const LexedSource lexed = LexOrDie("'a\xFF");
    ASSERT_EQ(lexed.diagnostics.size(), 2u);
    EXPECT_EQ(lexed.diagnostics[0], (Diagnostic{{0, 1}, "unterminated string literal"}));
    EXPECT_EQ(lexed.diagnostics[1], (Diagnostic{{2, 1}, "invalid UTF-8"}));
}

TEST(LexerTest, NamesMayBe255BytesLongButNot256)
{
    const std::string longest(255, 'a');
    const std::string too_long(256, 'a');
    for (const std::string &source : {longest, "\"" + longest + "\"", ":" + longest})
    {
        EXPECT_TRUE(LexOrDie(source).diagnostics.empty()) << source.size() << " bytes";
    }
    for (const std::string &source : {too_long, "\"" + too_long + "\"", ":" + too_long})
    {
        const LexedSource lexed = LexOrDie(source);
        ASSERT_EQ(lexed.diagnostics.size(), 1u) << source.size() << " bytes";
        EXPECT_EQ(lexed.diagnostics[0].message, "name longer than 255 bytes");
    }
}

TEST(LexerTest, AQuotedNameIsMeasuredAfterUnquoting)
{
    // 254 letters plus one "" (a single quote character) make a 255-byte name.
    const std::string source = "\"" + std::string(254, 'a') + "\"\"\"";
    EXPECT_TRUE(LexOrDie(source).diagnostics.empty());
}

TEST(LexerTest, RandomBytesNeverBreakTheLexerPromises)
{
    // Inputs mix the characters that start or end tokens with arbitrary bytes, so the lexer
    // meets every kind of broken and half-finished token.
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    std::mt19937_64 rng(seed);
    const std::string interesting = "'\"-/*xX0b.e_?:;!<>|=a \n\r\t\\";
    std::uniform_int_distribution<std::size_t> length(0, 40);
    std::uniform_int_distribution<int> choice(0, 9);
    std::uniform_int_distribution<std::size_t> pick(0, interesting.size() - 1);
    std::uniform_int_distribution<int> any_byte(0, 255);
    for (int i = 0; i < 20000; ++i)
    {
        std::string source;
        for (std::size_t n = length(rng); n > 0; --n)
        {
            source += choice(rng) < 7 ? interesting[pick(rng)] : static_cast<char>(any_byte(rng));
        }
        const LexedSource lexed = LexOrDie(source);
        ASSERT_TRUE(test::KeepsLexerPromises(source, lexed)) << Printable(source);
    }
}

struct Fragment
{
    std::string text;
    TokenKind kind;
};

// Well-formed tokens of every kind, plus every punctuator and keyword.
std::vector<Fragment> ValidFragments()
{
    std::vector<Fragment> fragments = {
        {"users", TokenKind::kName},
        {"_tmp1", TokenKind::kName},
        {"Orders", TokenKind::kName},
        {"selected", TokenKind::kName},
        {"x", TokenKind::kName},
        {"\"Customer Name\"", TokenKind::kQuotedName},
        {"\"say \"\"hi\"\"\"", TokenKind::kQuotedName},
        {"\"café\"", TokenKind::kQuotedName},
        {"'it''s'", TokenKind::kString},
        {"''", TokenKind::kString},
        {"'two\nlines'", TokenKind::kString},
        {"'-- not a comment'", TokenKind::kString},
        {"42", TokenKind::kInteger},
        {"007", TokenKind::kInteger},
        {"1_000", TokenKind::kInteger},
        {"0xFF", TokenKind::kInteger},
        {"0o755", TokenKind::kInteger},
        {"0b1010", TokenKind::kInteger},
        {"3.14", TokenKind::kDecimal},
        {".5", TokenKind::kDecimal},
        {"5.", TokenKind::kDecimal},
        {"1e6", TokenKind::kDecimal},
        {"2.5E-3", TokenKind::kDecimal},
        {"X'CAFE'", TokenKind::kBlob},
        {"x''", TokenKind::kBlob},
        {"?", TokenKind::kParameter},
        {"?12", TokenKind::kParameter},
        {":region", TokenKind::kNamedParameter},
        {"!=", TokenKind::kNotEqual},
        {"/* c /* nested */ */", TokenKind::kBlockComment},
        {"-- a line comment", TokenKind::kLineComment},
    };
    for (int i = 0; i < kTokenKindCount; ++i)
    {
        const auto kind = static_cast<TokenKind>(i);
        if (IsPunctuator(kind) || IsKeyword(kind))
        {
            fragments.push_back({std::string(TokenKindName(kind)), kind});
        }
    }
    return fragments;
}

TEST(LexerTest, RandomSequencesOfValidTokensLexBackExactly)
{
    // Joins random well-formed tokens with random whitespace; the lexer must find exactly those
    // tokens again, with no diagnostics. Keywords appear in random letter case.
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    std::mt19937_64 rng(seed);
    const std::vector<Fragment> fragments = ValidFragments();
    const std::vector<std::string> separators = {" ", "  ", "\n", "\t", "\r\n"};
    std::uniform_int_distribution<std::size_t> pick(0, fragments.size() - 1);
    std::uniform_int_distribution<std::size_t> pick_separator(0, separators.size() - 1);
    std::uniform_int_distribution<int> count(1, 25);
    std::bernoulli_distribution lowercase(0.5);
    for (int i = 0; i < 3000; ++i)
    {
        std::string source;
        std::vector<TokenKind> expected;
        for (int n = count(rng); n > 0; --n)
        {
            Fragment fragment = fragments[pick(rng)];
            if (IsKeyword(fragment.kind))
            {
                for (char &c : fragment.text)
                {
                    c = lowercase(rng) ? static_cast<char>(c - 'A' + 'a') : c;
                }
            }
            source += fragment.text;
            // A line comment runs to the end of the line, so it must be followed by one.
            source +=
                fragment.kind == TokenKind::kLineComment ? "\n" : separators[pick_separator(rng)];
            expected.push_back(fragment.kind);
        }
        const LexedSource lexed = LexOrDie(source);
        ASSERT_TRUE(lexed.diagnostics.empty())
            << Printable(source) << ": " << lexed.diagnostics[0].message;
        ASSERT_EQ(KindsOf(lexed), expected) << Printable(source);
    }
}

} // namespace
} // namespace mapsql
