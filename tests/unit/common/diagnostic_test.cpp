#include "common/diagnostic.h"

#include <gtest/gtest.h>

#include <string>

namespace mapsql
{
namespace
{

TEST(RenderDiagnosticTest, MarksASingleCharacter)
{
    const std::string source = "SELECT id FROM people\nWHERE name = 'Ada;";
    const Diagnostic diagnostic{{35, 1}, "unterminated string literal"};
    EXPECT_EQ(RenderDiagnostic(diagnostic, source, "query.sql"),
              "error: unterminated string literal\n"
              " --> query.sql:2:14\n"
              "  |\n"
              "2 | WHERE name = 'Ada;\n"
              "  |              ^\n");
}

TEST(RenderDiagnosticTest, UnderlinesAWholeToken)
{
    const Diagnostic diagnostic{{9, 4}, "expected `;`, found `FROM`"};
    EXPECT_EQ(RenderDiagnostic(diagnostic, "SELECT 1 FROM", "input"),
              "error: expected `;`, found `FROM`\n"
              " --> input:1:10\n"
              "  |\n"
              "1 | SELECT 1 FROM\n"
              "  |          ^^^^\n");
}

TEST(RenderDiagnosticTest, AnEmptySpanAtTheEndGetsOneMarker)
{
    const Diagnostic diagnostic{{9, 0}, "expected `)`, found end of input"};
    EXPECT_EQ(RenderDiagnostic(diagnostic, "SELECT (1", "input"),
              "error: expected `)`, found end of input\n"
              " --> input:1:10\n"
              "  |\n"
              "1 | SELECT (1\n"
              "  |          ^\n");
}

TEST(RenderDiagnosticTest, TabsAndNonAsciiTextKeepTheMarkerAligned)
{
    // A tab is shown as four spaces, and é takes one column although it is two bytes.
    const std::string source = "\t'\xC3\xA9' @";
    const Diagnostic diagnostic{{6, 1}, "unexpected character `@`"};
    EXPECT_EQ(RenderDiagnostic(diagnostic, source, "input"), "error: unexpected character `@`\n"
                                                             " --> input:1:6\n"
                                                             "  |\n"
                                                             "1 |     '\xC3\xA9' @\n"
                                                             "  |         ^\n");
}

TEST(RenderDiagnosticTest, ASpanOverSeveralLinesIsMarkedToTheEndOfItsFirstLine)
{
    const Diagnostic diagnostic{{2, 9}, "unterminated block comment"};
    EXPECT_EQ(RenderDiagnostic(diagnostic, "a /* one\ntwo", "input"),
              "error: unterminated block comment\n"
              " --> input:1:3\n"
              "  |\n"
              "1 | a /* one\n"
              "  |   ^^^^^^\n");
}

TEST(RenderDiagnosticTest, TheGutterWidensWithTheLineNumber)
{
    std::string source;
    for (int i = 0; i < 11; ++i)
    {
        source += "x\n";
    }
    source += "@";
    const Diagnostic diagnostic{{22, 1}, "unexpected character `@`"};
    EXPECT_EQ(RenderDiagnostic(diagnostic, source, "input"), "error: unexpected character `@`\n"
                                                             "  --> input:12:1\n"
                                                             "   |\n"
                                                             "12 | @\n"
                                                             "   | ^\n");
}

} // namespace
} // namespace mapsql

namespace mapsql
{
namespace
{

TEST(RenderDiagnosticTest, APieceOfAFileShowsTheFilesLineNumbers)
{
    EXPECT_EQ(RenderDiagnostic({{7, 4}, "there is no column nope"}, "SELECT nope FROM t;",
                               "script.sql", 120),
              "error: there is no column nope\n"
              "   --> script.sql:120:8\n"
              "    |\n"
              "120 | SELECT nope FROM t;\n"
              "    |        ^^^^\n");
}

} // namespace
} // namespace mapsql
