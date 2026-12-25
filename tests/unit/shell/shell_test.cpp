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
    // The `;` after SELECT 2 doesn't end the FOR; the one after END FOR does. Each of the loop's
    // queries prints its result.
    const Session session =
        RunSession("FOR r IN (SELECT 1 AS a) DO\n  SELECT r.a + 1 AS b;\nEND FOR;\n");
    EXPECT_EQ(session.exit_code, 0) << session.err;
    EXPECT_EQ(session.out, " b\n---\n 2\n(1 row)\n");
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
    const Session session = RunSession("CREATE ROLE analyst;\nBEGIN;\n");
    EXPECT_EQ(session.exit_code, 1);
    EXPECT_EQ(session.err, "error: roles and privileges arrive in Part 10 of the roadmap\n"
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

namespace mapsql
{
namespace
{

constexpr const char *kPeople = "CREATE TABLE people (id INT, name TEXT);\n"
                                "INSERT INTO people VALUES (1, 'ada, \"the first\"'), (2, NULL);\n";

TEST(ShellTest, CsvModeQuotesFieldsThatNeedIt)
{
    const Session session =
        RunSession(std::string(kPeople) + ".mode csv\nSELECT * FROM people ORDER BY id;\n");
    EXPECT_EQ(session.exit_code, 0) << session.err;
    EXPECT_EQ(session.out, "CREATE TABLE\nINSERT 2\n"
                           "id,name\n"
                           "1,\"ada, \"\"the first\"\"\"\n"
                           "2,NULL\n");
}

TEST(ShellTest, JsonModeWritesAnArrayOfObjects)
{
    const Session session =
        RunSession(std::string(kPeople) + ".mode json\nSELECT id, name, id > 1 AS later, 1.50 AS "
                                          "price FROM people ORDER BY id;\n");
    EXPECT_EQ(session.exit_code, 0) << session.err;
    EXPECT_EQ(
        session.out,
        "CREATE TABLE\nINSERT 2\n"
        "[{\"id\": 1, \"name\": \"ada, \\\"the first\\\"\", \"later\": false, \"price\": 1.50},\n"
        " {\"id\": 2, \"name\": null, \"later\": true, \"price\": 1.50}]\n");
}

TEST(ShellTest, NullvalueChangesHowNullIsShown)
{
    const Session session =
        RunSession(std::string(kPeople) + ".nullvalue -\nSELECT name FROM people ORDER BY id;\n");
    EXPECT_EQ(session.out, "CREATE TABLE\nINSERT 2\n"
                           " name\n"
                           "------------------\n"
                           " ada, \"the first\"\n"
                           " -\n"
                           "(2 rows)\n");
}

TEST(ShellTest, ModeNeedsAKnownName)
{
    const Session session = RunSession(".mode xml\n");
    EXPECT_EQ(session.exit_code, 1);
    EXPECT_EQ(session.err, "usage: .mode table|csv|json\n");
}

TEST(ShellTest, TablesListsTablesAndViews)
{
    const Session session = RunSession("CREATE TABLE b (x INT); CREATE TABLE a (y INT);\n"
                                       "CREATE VIEW c AS SELECT 1;\n.tables\n");
    EXPECT_EQ(session.out, "CREATE TABLE\nCREATE TABLE\nCREATE VIEW\na\nb\nc\n");
}

TEST(ShellTest, SchemaShowsStatementsThatRebuildTheTables)
{
    const std::string definitions =
        "CREATE TABLE parent (id BIGINT PRIMARY KEY, code VARCHAR(4) UNIQUE) USING PAX;\n"
        "CREATE TABLE child (id INTEGER NOT NULL DEFAULT 7, parent BIGINT REFERENCES parent "
        "ON DELETE CASCADE, CHECK (id > 0)) WITH LAYOUT '{\"layout\": \"hybrid\", \"groups\": "
        "[{\"columns\": [\"id\"]}, {\"columns\": [\"parent\"], \"format\": \"column\"}]}';\n"
        "CREATE VIEW kids (n) AS SELECT count(*) FROM child;\n";
    const Session first = RunSession(definitions + ".schema\n");
    EXPECT_EQ(first.exit_code, 0) << first.err;
    const std::string schema = first.out.substr(first.out.find("CREATE TABLE child"));
    EXPECT_EQ(schema,
              "CREATE TABLE child (id INTEGER NOT NULL DEFAULT 7, parent BIGINT, CONSTRAINT "
              "child_check CHECK (id > 0), CONSTRAINT child_parent_fkey FOREIGN KEY (parent) "
              "REFERENCES parent ON DELETE CASCADE) WITH LAYOUT '{\"layout\":\"hybrid\","
              "\"row_group_size\":2048,\"groups\":[{\"columns\":[\"id\"],\"format\":\"row\"},"
              "{\"columns\":[\"parent\"],\"format\":\"column\"}]}';\n"
              "CREATE TABLE parent (id BIGINT NOT NULL, code VARCHAR(4), CONSTRAINT parent_pkey "
              "PRIMARY KEY (id), CONSTRAINT parent_code_key UNIQUE (code)) USING PAX;\n"
              "CREATE VIEW kids (n) AS SELECT count(*) FROM child;\n");
    // Run in a fresh shell (parent first, since child refers to it), the statements give the
    // same schema back.
    const std::string parent = schema.substr(schema.find("CREATE TABLE parent"));
    const std::string rebuilt = parent.substr(0, parent.find('\n') + 1) +
                                schema.substr(0, schema.find('\n') + 1) +
                                "CREATE VIEW kids (n) AS SELECT count(*) FROM child;\n";
    const Session second = RunSession(rebuilt + ".schema\n");
    EXPECT_EQ(second.exit_code, 0) << second.err;
    EXPECT_EQ(second.out.substr(second.out.find("CREATE TABLE child")), schema);
}

TEST(ShellTest, ReadRunsAFile)
{
    const std::string path = (std::filesystem::temp_directory_path() /
                              ("mapsql_read_" + std::to_string(std::random_device{}()) + ".sql"))
                                 .string();
    {
        std::ofstream file(path);
        file << "CREATE TABLE t (a INT);\nINSERT INTO t VALUES (1), (2);\n.mode csv\n"
                "SELECT nope FROM t;\n";
    }
    const Session session = RunSession(".read " + path + "\nSELECT sum(a) AS total FROM t;\n");
    std::filesystem::remove(path);
    EXPECT_EQ(session.exit_code, 1); // the file's last statement failed
    EXPECT_EQ(session.out, "CREATE TABLE\nINSERT 2\ntotal\n3\n");
    // Errors name the file they came from.
    EXPECT_NE(session.err.find("--> " + path + ":4:8"), std::string::npos) << session.err;
    EXPECT_EQ(RunSession(".read /nonexistent/file.sql\n").err,
              "error: can't read /nonexistent/file.sql\n");
}

} // namespace
} // namespace mapsql
