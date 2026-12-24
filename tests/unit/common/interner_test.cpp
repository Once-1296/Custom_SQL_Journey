#include "common/interner.h"

#include "support/expect_assert.h"
#include "support/random.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace mapsql
{
namespace
{

TEST(InternerTest, TheSameTextAlwaysGetsTheSameSymbol)
{
    Interner interner;
    const Symbol first = interner.Intern("users");
    const Symbol second = interner.Intern(std::string("us") + "ers"); // equal text, other buffer
    EXPECT_EQ(first, second);
    EXPECT_EQ(interner.Size(), 1u);
}

TEST(InternerTest, DifferentTextsGetDifferentSymbols)
{
    Interner interner;
    EXPECT_NE(interner.Intern("users"), interner.Intern("orders"));
    EXPECT_EQ(interner.Size(), 2u);
}

TEST(InternerTest, LookupReturnsTheInternedText)
{
    Interner interner;
    const Symbol symbol = interner.Intern("customer_id");
    EXPECT_EQ(interner.Lookup(symbol), "customer_id");
}

TEST(InternerTest, SymbolsAreNumberedDenselyInFirstSeenOrder)
{
    Interner interner;
    EXPECT_EQ(interner.Intern("a").Value(), 0u);
    EXPECT_EQ(interner.Intern("b").Value(), 1u);
    EXPECT_EQ(interner.Intern("a").Value(), 0u);
    EXPECT_EQ(interner.Intern("c").Value(), 2u);
    EXPECT_EQ(interner.Size(), 3u);
}

TEST(InternerTest, FindReturnsExistingSymbolsAndNeverAdds)
{
    Interner interner;
    EXPECT_EQ(interner.Find("users"), std::nullopt);
    EXPECT_EQ(interner.Size(), 0u);

    const Symbol symbol = interner.Intern("users");
    EXPECT_EQ(interner.Find("users"), symbol);
    EXPECT_EQ(interner.Find("orders"), std::nullopt);
    EXPECT_EQ(interner.Size(), 1u);
}

TEST(InternerTest, InterningIsCaseSensitive)
{
    // Case folding is SQL's business: the lexer decides which spellings mean the same name.
    Interner interner;
    EXPECT_NE(interner.Intern("Users"), interner.Intern("users"));
}

TEST(InternerTest, TheEmptyStringCanBeInterned)
{
    Interner interner;
    const Symbol empty = interner.Intern("");
    EXPECT_EQ(interner.Lookup(empty), "");
    EXPECT_EQ(interner.Intern(""), empty);
    EXPECT_EQ(interner.Find(""), empty);
}

TEST(InternerTest, EmbeddedNulBytesArePartOfTheText)
{
    Interner interner;
    const std::string_view with_nul("a\0b", 3);
    const Symbol symbol = interner.Intern(with_nul);
    EXPECT_NE(symbol, interner.Intern("a"));
    EXPECT_EQ(interner.Lookup(symbol), with_nul);
}

TEST(InternerTest, TheInternerKeepsItsOwnCopyOfTheText)
{
    Interner interner;
    std::string buffer = "orders";
    const Symbol symbol = interner.Intern(buffer);
    buffer = "XXXXXX";
    EXPECT_EQ(interner.Lookup(symbol), "orders");
    EXPECT_EQ(interner.Find("orders"), symbol);
}

TEST(InternerTest, LookedUpTextIsNulTerminated)
{
    Interner interner;
    const std::string_view text = interner.Lookup(interner.Intern("amount"));
    EXPECT_EQ(text.data()[text.size()], '\0');
}

TEST(InternerTest, LookedUpTextStaysValidAsTheInternerGrows)
{
    Interner interner;
    const Symbol first = interner.Intern("first");
    const std::string_view first_text = interner.Lookup(first);
    for (int i = 0; i < 100000; ++i)
    {
        interner.Intern("name_" + std::to_string(i));
    }
    EXPECT_EQ(first_text, "first"); // AddressSanitizer would catch text freed or moved by growth
    EXPECT_EQ(interner.Lookup(first), "first");
    EXPECT_EQ(interner.Size(), 100001u);
}

TEST(InternerTest, MovingAnInternerKeepsItsSymbolsAndText)
{
    Interner source;
    const Symbol symbol = source.Intern("users");
    const std::string_view text = source.Lookup(symbol);
    const Interner destination(std::move(source));
    EXPECT_EQ(destination.Lookup(symbol), "users");
    EXPECT_EQ(destination.Find("users"), symbol);
    EXPECT_EQ(text, "users");
}

TEST(InternerTest, MatchesAReferenceMapOnRandomInput)
{
    // Model-based test: an std::unordered_map plays the role of a trivially correct interner.
    // Short strings over a three-letter alphabet make the same text come back often.
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    std::mt19937_64 rng(seed);
    std::uniform_int_distribution<std::size_t> length_distribution(0, 4);
    std::uniform_int_distribution<int> letter_distribution('a', 'c');

    Interner interner;
    std::unordered_map<std::string, Symbol> reference;
    for (int i = 0; i < 20000; ++i)
    {
        std::string text(length_distribution(rng), ' ');
        for (char &letter : text)
        {
            letter = static_cast<char>(letter_distribution(rng));
        }
        const Symbol symbol = interner.Intern(text);
        const Symbol expected = reference.try_emplace(text, symbol).first->second;
        ASSERT_EQ(symbol, expected) << "\"" << text << "\" got a second symbol";
        ASSERT_EQ(interner.Lookup(symbol), text);
    }
    EXPECT_EQ(interner.Size(), reference.size());
}

TEST(InternerDeathTest, LookupRejectsASymbolItDidNotCreate)
{
    Interner interner;
    interner.Intern("only");
    MAPSQL_EXPECT_ASSERT_FAILURE(static_cast<void>(interner.Lookup(Symbol(5))));
}

TEST(InternerDeathTest, LookupRejectsTheInvalidSymbol)
{
    Interner interner;
    MAPSQL_EXPECT_ASSERT_FAILURE(static_cast<void>(interner.Lookup(Symbol::Invalid())));
}

} // namespace
} // namespace mapsql
