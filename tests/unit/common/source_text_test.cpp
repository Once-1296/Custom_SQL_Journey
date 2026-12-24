#include "common/source_text.h"

#include "support/expect_assert.h"

#include <gtest/gtest.h>

#include <sstream>
#include <string_view>

namespace mapsql
{
namespace
{

TEST(SourceSpanTest, EndIsOneByteAfterTheSpan)
{
    EXPECT_EQ((SourceSpan{3, 4}.End()), 7u);
    EXPECT_EQ((SourceSpan{3, 0}.End()), 3u);
}

TEST(LineIndexTest, PositionsOnASingleLineCountFromOne)
{
    const LineIndex index("SELECT 1");
    EXPECT_EQ(index.Locate(0), (LineColumn{1, 1}));
    EXPECT_EQ(index.Locate(7), (LineColumn{1, 8}));
    EXPECT_EQ(index.LineCount(), 1u);
}

TEST(LineIndexTest, TheEndOfTheTextIsAValidPosition)
{
    const LineIndex index("ab");
    EXPECT_EQ(index.Locate(2), (LineColumn{1, 3}));
}

TEST(LineIndexTest, LfCrLfAndALoneCrEachEndALine)
{
    // Lines: "a", "b", "c", "d".
    const LineIndex index("a\nb\r\nc\rd");
    EXPECT_EQ(index.LineCount(), 4u);
    EXPECT_EQ(index.Locate(2), (LineColumn{2, 1})); // b
    EXPECT_EQ(index.Locate(5), (LineColumn{3, 1})); // c
    EXPECT_EQ(index.Locate(7), (LineColumn{4, 1})); // d
}

TEST(LineIndexTest, ALineBreakBelongsToTheLineItEnds)
{
    const LineIndex index("ab\r\ncd");
    EXPECT_EQ(index.Locate(2), (LineColumn{1, 3})); // the CR
    EXPECT_EQ(index.Locate(3), (LineColumn{1, 4})); // the LF of the same CR LF
    EXPECT_EQ(index.Locate(4), (LineColumn{2, 1}));
}

TEST(LineIndexTest, ColumnsCountCharactersNotBytes)
{
    const LineIndex index("\xC3\xA9 = 1");          // "é = 1": é is two bytes but one column
    EXPECT_EQ(index.Locate(2), (LineColumn{1, 2})); // the space after é
    EXPECT_EQ(index.Locate(3), (LineColumn{1, 3})); // =
}

TEST(LineIndexTest, AnOffsetInsideACharacterLocatesThatCharacter)
{
    const LineIndex index("a\xC3\xA9");
    EXPECT_EQ(index.Locate(2), (LineColumn{1, 2})); // the second byte of é
}

TEST(LineIndexTest, ATabAndAnInvalidByteAreOneColumnEach)
{
    const LineIndex index("\t\xFFx");
    EXPECT_EQ(index.Locate(1), (LineColumn{1, 2}));
    EXPECT_EQ(index.Locate(2), (LineColumn{1, 3}));
}

TEST(LineIndexTest, LineReturnsTheTextWithoutItsLineBreak)
{
    const LineIndex index("a\r\nbb\n\nccc");
    ASSERT_EQ(index.LineCount(), 4u);
    EXPECT_EQ(index.Line(1), "a");
    EXPECT_EQ(index.Line(2), "bb");
    EXPECT_EQ(index.Line(3), "");
    EXPECT_EQ(index.Line(4), "ccc");
}

TEST(LineIndexTest, ATrailingLineBreakStartsAnEmptyLastLine)
{
    const LineIndex index("a\n");
    EXPECT_EQ(index.LineCount(), 2u);
    EXPECT_EQ(index.Line(2), "");
    EXPECT_EQ(index.Locate(2), (LineColumn{2, 1}));
}

TEST(LineIndexTest, AnEmptyTextHasOneEmptyLine)
{
    const LineIndex index("");
    EXPECT_EQ(index.LineCount(), 1u);
    EXPECT_EQ(index.Line(1), "");
    EXPECT_EQ(index.Locate(0), (LineColumn{1, 1}));
}

TEST(LineIndexTest, PositionsPrintAsLineColonColumn)
{
    std::ostringstream out;
    out << LineColumn{2, 14};
    EXPECT_EQ(out.str(), "2:14");
}

TEST(LineIndexDeathTest, LocateRejectsOffsetsPastTheEnd)
{
    const LineIndex index("ab");
    MAPSQL_EXPECT_ASSERT_FAILURE(static_cast<void>(index.Locate(3)));
}

TEST(LineIndexDeathTest, LineRejectsLinesThatDontExist)
{
    const LineIndex index("a\nb");
    MAPSQL_EXPECT_ASSERT_FAILURE(static_cast<void>(index.Line(0)));
    MAPSQL_EXPECT_ASSERT_FAILURE(static_cast<void>(index.Line(3)));
}

} // namespace
} // namespace mapsql
