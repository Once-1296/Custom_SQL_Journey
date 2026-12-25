#include "shell.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <random>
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

constexpr const char *kNoTables = " name | layout | rows\n"
                                  "------+--------+------\n"
                                  "(0 rows)\n";

TEST(ShellTest, AStatementEndsAtItsSemicolon)
{
    const Session session = RunSession("CREATE TABLE a (x INT); CREATE TABLE b (y INT);\n");
    EXPECT_EQ(session.exit_code, 0);
    EXPECT_EQ(session.out, "CREATE TABLE\nCREATE TABLE\n");
    EXPECT_EQ(session.err, "");
}

TEST(ShellTest, AStatementMaySpanLines)
{
    const Session session = RunSession("CREATE TABLE a (\n  x INT\n);\nSHOW\nTABLES;\n");
    EXPECT_EQ(session.out, "CREATE TABLE\n"
                           " name | layout | rows\n"
                           "------+--------+------\n"
                           " a    | row    | 0\n"
                           "(1 row)\n");
}

TEST(ShellTest, ASemicolonInsideAStringDoesNotEndTheStatement)
{
    // Split at that `;`, the first half would be an unterminated string. Whole, the string is a
    // layout file name that doesn't exist.
    const Session session = RunSession("CREATE TABLE t (a INT) WITH LAYOUT 'no;\nsuch.json';\n");
    EXPECT_EQ(session.exit_code, 1);
    EXPECT_NE(session.err.find("can't read the layout file"), std::string::npos) << session.err;
    EXPECT_EQ(session.err.find("unterminated"), std::string::npos) << session.err;
}

TEST(ShellTest, ABlockEndsAtTheSemicolonAfterItsEnd)
{
    const Session session = RunSession("FOR r IN (SELECT 1) DO\n  SELECT 2;\nEND FOR;\n");
    EXPECT_EQ(session.exit_code, 1);
    EXPECT_EQ(session.err, "error: scripting statements (variables, control flow, functions and "
                           "procedures) arrive in Part 5 of the roadmap\n");
}

TEST(ShellTest, TheLastStatementOfAScriptMayLeaveOutItsSemicolon)
{
    const Session session = RunSession("SHOW TABLES");
    EXPECT_EQ(session.exit_code, 0);
    EXPECT_EQ(session.out, kNoTables);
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
    const Session session = RunSession("SELECT 1 FROM;\nSHOW TABLES;\n");
    EXPECT_EQ(session.exit_code, 1);
    EXPECT_EQ(session.out, kNoTables);
}

TEST(ShellTest, StatementsThatArriveLaterSaySo)
{
    const Session session = RunSession("CREATE INDEX i ON t (a);\nBEGIN;\n");
    EXPECT_EQ(session.exit_code, 1);
    EXPECT_EQ(session.err, "error: indexes arrive in Part 8 of the roadmap\n"
                           "error: transactions arrive in Part 9 of the roadmap\n");
}

TEST(ShellTest, QueriesPrintTheirRowsWithNullShownAsNull)
{
    const Session session = RunSession("CREATE TABLE t (a INT, b TEXT);\n"
                                       "INSERT INTO t VALUES (1, 'one'), (2, NULL);\n"
                                       "SELECT a, b, a * 10 AS ten FROM t ORDER BY a;\n");
    EXPECT_EQ(session.exit_code, 0) << session.err;
    EXPECT_EQ(session.out, "CREATE TABLE\n"
                           "INSERT 2\n"
                           " a | b    | ten\n"
                           "---+------+-----\n"
                           " 1 | one  | 10\n"
                           " 2 | NULL | 20\n"
                           "(2 rows)\n");
}

TEST(ShellTest, ErrorsInAStatementPointAtTheirSource)
{
    const Session session = RunSession("SELECT 1 +\n  'a';\n");
    EXPECT_EQ(session.exit_code, 1);
    EXPECT_EQ(session.err, "error: `+` can't combine BIGINT and TEXT; it needs numbers\n"
                           " --> <stdin>:1:8\n"
                           "  |\n"
                           "1 | SELECT 1 +\n"
                           "  |        ^^^\n");
}

TEST(ShellTest, LayoutsCanBeShownAndChanged)
{
    const Session session = RunSession("CREATE TABLE t (a INT, b TEXT) USING COLUMN;\n"
                                       "ALTER TABLE t SET LAYOUT '{\"layout\": \"pax\"}';\n"
                                       "SHOW LAYOUT t;\n");
    EXPECT_EQ(session.exit_code, 0) << session.err;
    EXPECT_EQ(session.out, "CREATE TABLE\n"
                           "ALTER TABLE\n"
                           "{\n"
                           "  \"layout\": \"pax\",\n"
                           "  \"row_group_size\": 2048\n"
                           "}\n");
}

TEST(ShellTest, TheAstCommandShowsSyntaxTrees)
{
    const Session session = RunSession(".ast on\nSHOW TABLES;\n.ast off\nSHOW TABLES;\n");
    EXPECT_EQ(session.out, std::string("show-stmt\n"
                                       "  SHOW\n"
                                       "  TABLES\n"
                                       "  ;\n") +
                               kNoTables + kNoTables);
}

TEST(ShellTest, QuitStopsReading)
{
    const Session session = RunSession("CREATE TABLE a (x INT);\n.quit\nCREATE TABLE b (x INT);\n");
    EXPECT_EQ(session.out, "CREATE TABLE\n");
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
    const Session session = RunSession("SHOW\nTABLES;\n", options);
    EXPECT_NE(session.out.find("Type .help for help."), std::string::npos);
    EXPECT_NE(session.out.find("disappears on exit"), std::string::npos);
    EXPECT_NE(session.out.find("mapsql> "), std::string::npos);
    EXPECT_NE(session.out.find("   ...> "), std::string::npos);
}

TEST(ShellTest, ADatabaseFileKeepsItsTables)
{
    const std::string path = (std::filesystem::temp_directory_path() /
                              ("mapsql_shell_test_" + std::to_string(std::random_device{}())))
                                 .string();
    ShellOptions options;
    options.database_path = path;
    EXPECT_EQ(RunSession("CREATE TABLE kept (x INT) USING PAX;\n", options).exit_code, 0);
    const Session second = RunSession("SHOW TABLES;\n", options);
    std::filesystem::remove(path);
    EXPECT_EQ(second.out, " name | layout | rows\n"
                          "------+--------+------\n"
                          " kept | pax    | 0\n"
                          "(1 row)\n");
}

TEST(ShellTest, AFileThatIsntADatabaseIsRefused)
{
    const std::string path = (std::filesystem::temp_directory_path() /
                              ("mapsql_shell_test_" + std::to_string(std::random_device{}())))
                                 .string();
    {
        std::ofstream file(path);
        file << std::string(1000, 'x');
    }
    ShellOptions options;
    options.database_path = path;
    const Session session = RunSession("SHOW TABLES;\n", options);
    std::filesystem::remove(path);
    EXPECT_EQ(session.exit_code, 1);
    EXPECT_EQ(session.err, "error: the file is not a MapSQL database\n");
}

} // namespace
} // namespace mapsql
