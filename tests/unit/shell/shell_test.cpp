#include "shell.h"

#include <gtest/gtest.h>

#include <sstream>
#include <string>
#include <utility>

namespace mapsql
{
namespace
{

struct Session
{
    int exit_code;
    std::string out;
    std::string err;
};

Session RunSession(const std::string &input, ShellOptions options = {})
{
    std::istringstream in(input);
    std::ostringstream out;
    std::ostringstream err;
    const int exit_code = RunShell(in, out, err, std::move(options));
    return {exit_code, out.str(), err.str()};
}

constexpr const char *kRunsLater = " (statements run from Part 4 of the roadmap)\n";

TEST(ShellTest, AStatementEndsAtItsSemicolon)
{
    const Session session = RunSession("SELECT 1; SELECT 2;\n");
    EXPECT_EQ(session.exit_code, 0);
    EXPECT_EQ(session.out,
              std::string("parsed query-stmt") + kRunsLater + "parsed query-stmt" + kRunsLater);
    EXPECT_EQ(session.err, "");
}

TEST(ShellTest, AStatementMaySpanLines)
{
    const Session session = RunSession("SELECT a\nFROM t\nWHERE a > 1;\n");
    EXPECT_EQ(session.out, std::string("parsed query-stmt") + kRunsLater);
}

TEST(ShellTest, ASemicolonInsideAStringDoesNotEndTheStatement)
{
    // If the shell split at that `;`, the first half would be an unterminated string.
    const Session session = RunSession("SELECT 'a;\nb';\n");
    EXPECT_EQ(session.exit_code, 0);
    EXPECT_EQ(session.out, std::string("parsed query-stmt") + kRunsLater);
}

TEST(ShellTest, ABlockEndsAtTheSemicolonAfterItsEnd)
{
    const Session session = RunSession("FOR r IN (SELECT 1) DO\n  SELECT 2;\nEND FOR;\n");
    EXPECT_EQ(session.exit_code, 0);
    EXPECT_EQ(session.out, std::string("parsed for-stmt") + kRunsLater);
}

TEST(ShellTest, TheLastStatementOfAScriptMayLeaveOutItsSemicolon)
{
    const Session session = RunSession("SELECT 1");
    EXPECT_EQ(session.exit_code, 0);
    EXPECT_EQ(session.out, std::string("parsed query-stmt") + kRunsLater);
}

TEST(ShellTest, SyntaxErrorsAreShownWithTheSourceLine)
{
    const Session session = RunSession("SELECT 1 FROM;\n");
    EXPECT_EQ(session.exit_code, 1);
    EXPECT_EQ(session.out, "");
    EXPECT_EQ(session.err, "error: expected a table name or `(`, found `;`\n"
                           " --> <stdin>:1:14\n"
                           "  |\n"
                           "1 | SELECT 1 FROM;\n"
                           "  |              ^\n");
}

TEST(ShellTest, AStatementAfterAnErrorStillRuns)
{
    const Session session = RunSession("SELECT 1 FROM;\nSELECT 2;\n");
    EXPECT_EQ(session.exit_code, 1);
    EXPECT_EQ(session.out, std::string("parsed query-stmt") + kRunsLater);
}

TEST(ShellTest, TheAstCommandShowsSyntaxTrees)
{
    const Session session = RunSession(".ast on\nSELECT 1;\n.ast off\nSELECT 2;\n");
    EXPECT_EQ(session.out, "query-stmt\n"
                           "  query\n"
                           "    select-core\n"
                           "      SELECT\n"
                           "      select-item\n"
                           "        literal 1\n"
                           "  ;\n" +
                               std::string("parsed query-stmt") + kRunsLater);
}

TEST(ShellTest, QuitStopsReading)
{
    const Session session = RunSession("SELECT 1;\n.quit\nSELECT 2;\n");
    EXPECT_EQ(session.out, std::string("parsed query-stmt") + kRunsLater);
}

TEST(ShellTest, HelpListsTheCommands)
{
    const Session session = RunSession(".help\n");
    EXPECT_NE(session.out.find(".ast [on|off]"), std::string::npos);
    EXPECT_EQ(session.exit_code, 0);
}

TEST(ShellTest, AnUnknownCommandIsAnError)
{
    const Session session = RunSession(".frobnicate\n");
    EXPECT_EQ(session.exit_code, 1);
    EXPECT_EQ(session.err, "unknown command .frobnicate; type .help for the list\n");
}

TEST(ShellTest, InteractiveShellsShowPromptsWhileAStatementIsUnfinished)
{
    ShellOptions options;
    options.interactive = true;
    const Session session = RunSession("SELECT\n1;\n", options);
    EXPECT_NE(session.out.find("Type .help for help."), std::string::npos);
    EXPECT_NE(session.out.find("mapsql> "), std::string::npos);
    EXPECT_NE(session.out.find("   ...> "), std::string::npos);
}

} // namespace
} // namespace mapsql
