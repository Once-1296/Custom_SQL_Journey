#include "common/sql_text.h"

#include <gtest/gtest.h>

#include <string>

namespace mapsql
{
namespace
{

TEST(SqlTextTest, QuotingDoublesSingleQuotes)
{
    EXPECT_EQ(QuoteSqlString("abc"), "'abc'");
    EXPECT_EQ(QuoteSqlString("it's"), "'it''s'");
    EXPECT_EQ(QuoteSqlString(""), "''");
    EXPECT_EQ(QuoteSqlString("''"), "''''''");
}

TEST(SqlTextTest, MessagesShowTextAsABacktickedLiteral)
{
    EXPECT_EQ(TextForMessage("2026-02-30"), "`'2026-02-30'`");
    EXPECT_EQ(TextForMessage("it's"), "`'it''s'`");
    EXPECT_EQ(TextForMessage(std::string(40, 'x')), "`'" + std::string(40, 'x') + "'`");
}

TEST(SqlTextTest, MessagesShortenLongTextToFortyCharacters)
{
    EXPECT_EQ(TextForMessage(std::string(41, 'x')), "`'" + std::string(40, 'x') + "...'`");
    // Characters, not bytes: each "é" is two bytes, and none is cut in half.
    std::string accents;
    for (int i = 0; i < 50; ++i)
    {
        accents += "\xC3\xA9";
    }
    EXPECT_EQ(TextForMessage(accents), "`'" + accents.substr(0, 80) + "...'`");
}

} // namespace
} // namespace mapsql
