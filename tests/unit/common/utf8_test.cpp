#include "common/utf8.h"

#include "support/expect_assert.h"
#include "support/random.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <random>
#include <string>
#include <string_view>

namespace mapsql
{
namespace
{

// Decodes the first character of `bytes`.
Utf8Char DecodeFirst(std::string_view bytes)
{
    return DecodeUtf8(bytes, 0);
}

void ExpectValid(std::string_view bytes, char32_t code_point)
{
    SCOPED_TRACE(FormatCodePoint(code_point));
    const Utf8Char decoded = DecodeFirst(bytes);
    EXPECT_TRUE(decoded.valid);
    EXPECT_EQ(decoded.code_point, code_point);
    EXPECT_EQ(decoded.length, bytes.size());
}

void ExpectInvalid(std::string_view bytes)
{
    const Utf8Char decoded = DecodeFirst(bytes);
    EXPECT_FALSE(decoded.valid);
    EXPECT_EQ(decoded.code_point, 0xFFFDu) << "invalid bytes decode as U+FFFD";
    EXPECT_EQ(decoded.length, 1u) << "an invalid sequence uses exactly one byte";
}

TEST(Utf8Test, DecodesEachEncodingLengthAtItsBoundaries)
{
    ExpectValid(std::string_view("\0", 1), 0x0000);
    ExpectValid("A", 0x0041);
    ExpectValid("\x7F", 0x007F);               // largest 1-byte
    ExpectValid("\xC2\x80", 0x0080);           // smallest 2-byte
    ExpectValid("\xC3\xA9", 0x00E9);           // é
    ExpectValid("\xDF\xBF", 0x07FF);           // largest 2-byte
    ExpectValid("\xE0\xA0\x80", 0x0800);       // smallest 3-byte
    ExpectValid("\xE2\x82\xAC", 0x20AC);       // €
    ExpectValid("\xEF\xBF\xBF", 0xFFFF);       // largest 3-byte
    ExpectValid("\xF0\x90\x80\x80", 0x10000);  // smallest 4-byte
    ExpectValid("\xF0\x9F\x98\x80", 0x1F600);  // 😀
    ExpectValid("\xF4\x8F\xBF\xBF", 0x10FFFF); // largest code point
}

TEST(Utf8Test, OverlongEncodingsAreInvalid)
{
    ExpectInvalid("\xC0\x80");         // U+0000 in two bytes
    ExpectInvalid("\xC1\xBF");         // U+007F in two bytes
    ExpectInvalid("\xE0\x80\x80");     // U+0000 in three bytes
    ExpectInvalid("\xE0\x9F\xBF");     // U+07FF in three bytes
    ExpectInvalid("\xF0\x80\x80\x80"); // U+0000 in four bytes
    ExpectInvalid("\xF0\x8F\xBF\xBF"); // U+FFFF in four bytes
}

TEST(Utf8Test, SurrogatesAreInvalid)
{
    ExpectInvalid("\xED\xA0\x80"); // U+D800
    ExpectInvalid("\xED\xBF\xBF"); // U+DFFF
}

TEST(Utf8Test, CodePointsAboveTheMaximumAreInvalid)
{
    ExpectInvalid("\xF4\x90\x80\x80"); // U+110000
    ExpectInvalid("\xF5\x80\x80\x80");
    ExpectInvalid("\xFF");
}

TEST(Utf8Test, AContinuationByteCannotStartACharacter)
{
    ExpectInvalid("\x80");
    ExpectInvalid("\xBF");
}

TEST(Utf8Test, TruncatedSequencesAreInvalid)
{
    ExpectInvalid("\xE2\x82");     // two of the three bytes of €
    ExpectInvalid("\xF0\x9F\x98"); // three of the four bytes of 😀
}

TEST(Utf8Test, ABadContinuationByteEndsTheSequenceAfterOneByte)
{
    // "\xE2(" is invalid, and because it uses only one byte the "(" decodes next.
    const std::string_view bytes = "\xE2(\xA1";
    ExpectInvalid(bytes);
    const Utf8Char next = DecodeUtf8(bytes, 1);
    EXPECT_TRUE(next.valid);
    EXPECT_EQ(next.code_point, U'(');
}

TEST(Utf8Test, DecodesAtAnOffsetInsideTheText)
{
    const Utf8Char euro = DecodeUtf8("a\xE2\x82\xACz", 1); // a € z ("z" isn't a hex digit)
    EXPECT_TRUE(euro.valid);
    EXPECT_EQ(euro.code_point, 0x20ACu);
    EXPECT_EQ(euro.length, 3u);
}

TEST(Utf8Test, AppendUtf8RoundTripsRandomCodePoints)
{
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    std::mt19937_64 rng(seed);
    std::uniform_int_distribution<std::uint32_t> any(0, 0x10FFFF);
    for (int i = 0; i < 100000; ++i)
    {
        const char32_t code_point = any(rng);
        if (code_point >= 0xD800 && code_point <= 0xDFFF)
        {
            continue; // surrogates can't be encoded
        }
        std::string bytes;
        AppendUtf8(bytes, code_point);
        const Utf8Char decoded = DecodeFirst(bytes);
        ASSERT_TRUE(decoded.valid) << FormatCodePoint(code_point);
        ASSERT_EQ(decoded.code_point, code_point);
        ASSERT_EQ(decoded.length, bytes.size());
    }
}

TEST(Utf8Test, FormatCodePointUsesAtLeastFourHexDigits)
{
    EXPECT_EQ(FormatCodePoint(0x0000), "U+0000");
    EXPECT_EQ(FormatCodePoint(0x00E9), "U+00E9");
    EXPECT_EQ(FormatCodePoint(0x1F600), "U+1F600");
    EXPECT_EQ(FormatCodePoint(0x10FFFF), "U+10FFFF");
}

TEST(Utf8Test, SpaceLikeCharactersAreRecognised)
{
    EXPECT_TRUE(IsNonAsciiSpace(0x00A0));  // no-break space
    EXPECT_TRUE(IsNonAsciiSpace(0x2003));  // em space
    EXPECT_TRUE(IsNonAsciiSpace(0x200B));  // zero-width space
    EXPECT_TRUE(IsNonAsciiSpace(0x3000));  // ideographic space
    EXPECT_TRUE(IsNonAsciiSpace(0xFEFF));  // zero-width no-break space
    EXPECT_FALSE(IsNonAsciiSpace(U' '));   // ASCII space is ordinary whitespace
    EXPECT_FALSE(IsNonAsciiSpace(0x00E9)); // é
    EXPECT_FALSE(IsNonAsciiSpace(0x200C)); // zero-width non-joiner joins scripts, not words
}

TEST(Utf8DeathTest, AppendUtf8RejectsSurrogates)
{
    std::string out;
    MAPSQL_EXPECT_ASSERT_FAILURE(AppendUtf8(out, 0xD800));
}

TEST(Utf8DeathTest, DecodeUtf8RejectsAnOffsetPastTheEnd)
{
    MAPSQL_EXPECT_ASSERT_FAILURE(static_cast<void>(DecodeUtf8("ab", 2)));
}

} // namespace
} // namespace mapsql
