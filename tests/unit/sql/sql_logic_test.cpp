// Runs the SQL tests in tests/sql/*.test, in the sqllogictest format described in
// tests/sql/README.md. Each file runs on a fresh in-memory database, once for every built-in
// layout, as the test <file>__<layout>: the same statements must give the same results however
// the tables are stored.

#include "engine/session.h"
#include "support/golden.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace mapsql
{
namespace
{

struct Record
{
    enum class Kind
    {
        kStatementOk,
        kStatementError,
        kQuery,
    };
    Kind kind = Kind::kStatementOk;
    int line = 0;                      // of the header
    std::size_t first = 0;             // the header's index among the file's lines
    std::size_t end = 0;               // just past the record's last line
    std::string types;                 // query: one letter per column
    bool rowsort = false;              // query: compare the rows sorted
    std::string message;               // statement error: the expected message
    std::string sql;                   // the statement, with its line breaks
    std::vector<std::string> expected; // query: the expected rows
    std::string connection;            // the connection it runs on ("" for the first)
};

struct TestFile
{
    std::string path;
    std::vector<std::string> lines;
    std::vector<Record> records;
    std::string problem;
};

TestFile LoadFile(const std::string &path)
{
    TestFile file;
    file.path = path;
    std::ifstream in(path, std::ios::binary);
    for (std::string line; std::getline(in, line);)
    {
        if (!line.empty() && line.back() == '\r')
        {
            line.pop_back();
        }
        file.lines.push_back(line);
    }
    std::size_t i = 0;
    std::string connection;
    while (i < file.lines.size())
    {
        const std::string &header = file.lines[i];
        if (header.empty() || header.starts_with('#'))
        {
            ++i;
            continue;
        }
        if (header.starts_with("connection "))
        {
            connection = header.substr(11);
            connection = connection == "default" ? "" : connection;
            ++i;
            continue;
        }
        if (header == "user" || header.starts_with("user "))
        {
            // A connection of its own, as that user; `user` alone goes back to the first one.
            connection = header == "user" ? "" : "user " + header.substr(5);
            ++i;
            continue;
        }
        Record record;
        record.line = static_cast<int>(i) + 1;
        record.first = i;
        record.connection = connection;
        if (header == "statement ok")
        {
            record.kind = Record::Kind::kStatementOk;
        }
        else if (header.starts_with("statement error"))
        {
            record.kind = Record::Kind::kStatementError;
            record.message = header.size() > 16 ? header.substr(16) : "";
        }
        else if (header.starts_with("query "))
        {
            record.kind = Record::Kind::kQuery;
            std::istringstream words(header.substr(6));
            words >> record.types;
            for (std::string option; words >> option;)
            {
                if (option == "rowsort")
                {
                    record.rowsort = true;
                }
                else
                {
                    file.problem = "line " + std::to_string(i + 1) + ": unknown option " + option;
                }
            }
        }
        else
        {
            file.problem = "line " + std::to_string(i + 1) + ": not a record: " + header;
            return file;
        }
        ++i;
        bool results = false;
        for (; i < file.lines.size() && !file.lines[i].empty(); ++i)
        {
            const std::string &line = file.lines[i];
            if (record.kind == Record::Kind::kQuery && line == "----")
            {
                results = true;
            }
            else if (results)
            {
                record.expected.push_back(line);
            }
            else
            {
                record.sql += (record.sql.empty() ? "" : "\n") + line;
            }
        }
        record.end = i;
        file.records.push_back(std::move(record));
    }
    return file;
}

// The letter sqllogictest uses for a column's type.
char TypeLetter(const LogicalType &type)
{
    switch (type.Id())
    {
    case TypeId::kSmallInt:
    case TypeId::kInteger:
    case TypeId::kBigInt:
        return 'I';
    case TypeId::kReal:
    case TypeId::kDouble:
        return 'R';
    case TypeId::kDecimal:
        return 'D';
    case TypeId::kText:
    case TypeId::kVarchar:
        return 'T';
    case TypeId::kBoolean:
        return 'B';
    default:
        return '?';
    }
}

std::string Cell(const Value &value)
{
    if (!value.IsNull() && value.Type().IsText() && value.GetBytes().empty())
    {
        return "(empty)";
    }
    return value.ToString();
}

// What actually happens for a record, in the record's own terms.
struct Outcome
{
    std::string error; // empty when the statement worked
    std::string types;
    std::vector<std::string> rows;
};

Outcome RunRecord(Session &session, const Record &record)
{
    Outcome outcome;
    const Result<std::vector<StatementResult>> results = session.Run(record.sql);
    if (!results.IsOk())
    {
        outcome.error = results.GetStatus().Message();
        return outcome;
    }
    if (results->empty())
    {
        return outcome;
    }
    // A script may produce several results (a loop's queries): their rows, in order, with the
    // first one's column types.
    bool typed = false;
    for (const StatementResult &result : *results)
    {
        if (result.columns.empty())
        {
            continue;
        }
        if (!typed)
        {
            for (const LogicalType &type : result.types)
            {
                outcome.types += TypeLetter(type);
            }
            typed = true;
        }
        for (const std::vector<Value> &row : result.rows)
        {
            std::string line;
            for (std::size_t i = 0; i < row.size(); ++i)
            {
                line += (i > 0 ? "\t" : "") + Cell(row[i]);
            }
            outcome.rows.push_back(std::move(line));
        }
    }
    if (record.rowsort)
    {
        std::sort(outcome.rows.begin(), outcome.rows.end());
    }
    return outcome;
}

// The record as the outcome would have it written, for MAPSQL_UPDATE_GOLDEN=1.
std::vector<std::string> Rewrite(const TestFile &file, const Record &record, const Outcome &outcome)
{
    std::vector<std::string> lines;
    switch (record.kind)
    {
    case Record::Kind::kStatementOk:
    case Record::Kind::kStatementError:
        lines.push_back(outcome.error.empty() ? "statement ok"
                                              : "statement error " + outcome.error);
        break;
    case Record::Kind::kQuery:
        if (!outcome.error.empty())
        {
            lines.push_back("statement error " + outcome.error);
            break;
        }
        lines.push_back("query " + outcome.types + (record.rowsort ? " rowsort" : ""));
        break;
    }
    for (std::size_t i = record.first + 1; i < record.end && file.lines[i] != "----"; ++i)
    {
        lines.push_back(file.lines[i]);
    }
    if (record.kind == Record::Kind::kQuery && outcome.error.empty())
    {
        lines.push_back("----");
        lines.insert(lines.end(), outcome.rows.begin(), outcome.rows.end());
    }
    return lines;
}

struct Case
{
    std::string path;
    std::string layout;
    std::string name;
};

void PrintTo(const Case &c, std::ostream *out)
{
    *out << c.name;
}

std::vector<Case> FindCases()
{
    std::vector<std::string> paths;
    for (const auto &entry : std::filesystem::directory_iterator(MAPSQL_SOURCE_DIR "/tests/sql"))
    {
        if (entry.path().extension() == ".test")
        {
            paths.push_back(entry.path().string());
        }
    }
    std::sort(paths.begin(), paths.end());
    std::vector<Case> cases;
    for (const std::string &path : paths)
    {
        const std::string stem = std::filesystem::path(path).stem().string();
        for (const char *layout : {"row", "column", "pax"})
        {
            cases.push_back({path, layout, stem + "__" + layout});
        }
    }
    return cases;
}

class SqlLogicTest : public testing::TestWithParam<Case>
{
};

TEST_P(SqlLogicTest, File)
{
    const Case &test_case = GetParam();
    const bool update = test::UpdatingGolden();
    if (update && test_case.layout != "row")
    {
        GTEST_SKIP() << "updating runs the row layout only";
    }
    const TestFile file = LoadFile(test_case.path);
    ASSERT_EQ(file.problem, "") << test_case.path;
    DatabaseOptions options;
    options.password_iterations = 1000; // CREATE USER is slow on purpose; tests needn't be
    std::unique_ptr<Database> database = Database::InMemory(options).Value();
    // `connection NAME` lines switch to another connection to the same database.
    struct Connection
    {
        std::unique_ptr<Database> database;
        std::unique_ptr<Session> session;
    };
    std::map<std::string, Connection> connections;
    connections[""].session = std::make_unique<Session>(*database);
    const auto session_for = [&](const std::string &name) -> Session &
    {
        Connection &connection = connections[name];
        if (connection.session == nullptr)
        {
            connection.database = database->Connect().Value();
            connection.session = std::make_unique<Session>(*connection.database);
            if (name.starts_with("user "))
            {
                connection.session->SetUser(name.substr(5));
            }
        }
        connection.session->SetDefaultLayout(test_case.layout);
        return *connection.session;
    };
    std::vector<std::string> rewritten;
    std::size_t copied = 0;
    for (const Record &record : file.records)
    {
        const testing::ScopedTrace trace(file.path.c_str(), record.line, record.sql);
        const Outcome outcome = RunRecord(session_for(record.connection), record);
        if (update)
        {
            rewritten.insert(rewritten.end(), file.lines.begin() + static_cast<long>(copied),
                             file.lines.begin() + static_cast<long>(record.first));
            const std::vector<std::string> lines = Rewrite(file, record, outcome);
            rewritten.insert(rewritten.end(), lines.begin(), lines.end());
            copied = record.end;
            continue;
        }
        switch (record.kind)
        {
        case Record::Kind::kStatementOk:
            EXPECT_EQ(outcome.error, "") << "the statement should work";
            break;
        case Record::Kind::kStatementError:
            EXPECT_EQ(outcome.error, record.message);
            break;
        case Record::Kind::kQuery:
            EXPECT_EQ(outcome.error, "") << "the query should work";
            if (outcome.error.empty())
            {
                EXPECT_EQ(outcome.types, record.types) << "the column types";
                EXPECT_EQ(outcome.rows, record.expected);
            }
            break;
        }
    }
    connections.clear(); // sessions first, then their connections
    if (update)
    {
        rewritten.insert(rewritten.end(), file.lines.begin() + static_cast<long>(copied),
                         file.lines.end());
        std::ofstream out(file.path, std::ios::binary | std::ios::trunc);
        for (const std::string &line : rewritten)
        {
            out << line << '\n';
        }
    }
}

INSTANTIATE_TEST_SUITE_P(Files, SqlLogicTest, testing::ValuesIn(FindCases()),
                         [](const testing::TestParamInfo<Case> &case_info)
                         { return case_info.param.name; });

} // namespace
} // namespace mapsql
