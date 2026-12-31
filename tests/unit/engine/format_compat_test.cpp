// Files MapSQL 2.2.0 wrote (tests/data/v2_2_0_layouts.db) open in 3.0 and read, change and check
// as they are: every layout (row, column, PAX, hybrid with a dictionary), B+tree indexes from
// before index entries kept their row IDs once (keyed values), a hash and a zone-map index, a
// view, a function, a procedure and an overflowing value. Indexes made now use 3.0's format
// beside the old ones.

#include "catalog/database.h"
#include "engine/session.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace mapsql
{
namespace
{

// A statement's rows as text, "1,ada; 2,bob", or "error: ...".
std::string Query(Session &session, const std::string &sql)
{
    const Result<std::vector<StatementResult>> results = session.Run(sql);
    if (!results.IsOk())
    {
        return "error: " + results.GetStatus().Message();
    }
    std::string text;
    for (const std::vector<Value> &row : results->back().rows)
    {
        text += text.empty() ? "" : "; ";
        for (std::size_t i = 0; i < row.size(); ++i)
        {
            text += (i > 0 ? "," : "") + row[i].ToString();
        }
    }
    return text;
}

// Queries over every table, index, the view and the function, with 2.2.0's answers (its shell
// on the file as committed).
struct Probe
{
    const char *sql;
    const char *answer;
};
const std::vector<Probe> kProbes = {
    {"SELECT count(*), count(city), sum(score), min(born), max(born) FROM people",
     "294,219,10951.50,2000-06-15,2019-06-15"},
    {"SELECT count(*), sum(id) FROM people WHERE city = 'Tokyo'", "75,11100"},
    {"SELECT id, city, score FROM people WHERE city = 'Lima' AND score > 70 ORDER BY id",
     "281,Lima,70.25; 285,Lima,71.25; 289,Lima,72.25; 293,Lima,73.25; 297,Lima,74.25"},
    {"SELECT id FROM people WHERE name = 'Person 42'", "42"},
    {"SELECT count(*) FROM people WHERE born = CAST('2005-06-15' AS DATE)", "15"},
    {"SELECT kind, count(*), sum(amount) FROM events GROUP BY kind ORDER BY kind",
     "NULL,166,62125.5; close,167,62625.0; open,167,62374.5"},
    {"SELECT status, count(*), sum(value) FROM readings GROUP BY status ORDER BY status",
     "bad,100,3093.75; ok,400,12500.0"},
    {"SELECT status, count(*), sum(amount), count(note) FROM orders GROUP BY status ORDER BY "
     "status",
     "open,116,17464.50,116; paid,59,8905.50,59; shipped,20,2880.00,20"},
    {"SELECT id, amount, note FROM orders WHERE customer_id = 3 ORDER BY id",
     "3,4.50,none; 20,30.00,gift; 37,55.50,none; 54,81.00,none; 71,106.50,none; "
     "88,132.00,gift; 105,157.50,none; 122,183.00,none; 139,208.50,none; 156,234.00,gift; "
     "173,259.50,none; 190,285.00,none"},
    {"SELECT count(*) FROM tokyo", "75"},
    {"SELECT tax(100)", "20.00"},
    {"SELECT id, length(body) FROM notes ORDER BY id", "1,4000; 2,5"},
};

class FormatCompatTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        // A file for each test: ctest runs them side by side.
        path_ =
            std::filesystem::temp_directory_path() /
            ("mapsql_compat_" +
             std::string(::testing::UnitTest::GetInstance()->current_test_info()->name()) + ".db");
        TearDown();
        std::filesystem::copy_file(
            std::filesystem::path(MAPSQL_SOURCE_DIR) / "tests/data/v2_2_0_layouts.db", path_);
    }
    void TearDown() override
    {
        std::filesystem::remove(path_);
        std::filesystem::remove(path_.string() + "-wal");
    }

    std::unique_ptr<Database> Open() { return Database::OpenPath(path_.string()).Value(); }

    // Every index's own structure checks out (TableIndex::CheckStructure).
    static void ExpectIndexesSound(Database &database)
    {
        for (const char *table : {"people", "events", "readings", "orders", "notes"})
        {
            for (const std::unique_ptr<TableIndex> &index : database.FindTable(table)->Indexes())
            {
                EXPECT_TRUE(index->CheckStructure().IsOk())
                    << index->Schema().name << ": " << index->CheckStructure();
            }
        }
    }

    // Each probe gives `answers` (2.2.0's, unless the test changed the rows), with indexes and
    // without them.
    static void ExpectAnswers(Session &session, const std::vector<std::string> &answers)
    {
        for (std::size_t i = 0; i < kProbes.size(); ++i)
        {
            session.SetUseIndexes(true);
            EXPECT_EQ(Query(session, kProbes[i].sql), answers[i]) << kProbes[i].sql;
            session.SetUseIndexes(false);
            EXPECT_EQ(Query(session, kProbes[i].sql), answers[i]) << kProbes[i].sql << " (scan)";
        }
        session.SetUseIndexes(true);
    }

    static std::vector<std::string> Answers()
    {
        std::vector<std::string> answers;
        for (const Probe &probe : kProbes)
        {
            answers.emplace_back(probe.answer);
        }
        return answers;
    }

    std::filesystem::path path_;
};

TEST_F(FormatCompatTest, AVersionTwoTwoFileReadsAsItWasWritten)
{
    std::unique_ptr<Database> database = Open();
    Session session(*database);
    // Opening it marks its catalog as 3.0's (version 4), which 2.x refuses to open.
    EXPECT_EQ(database->GetSetting("catalog_version"), "4");
    ExpectAnswers(session, Answers());
    ExpectIndexesSound(*database);
}

TEST_F(FormatCompatTest, AVersionTwoTwoFileTakesChangesAndNewIndexesAndKeepsThem)
{
    std::vector<std::string> answers = Answers();
    {
        std::unique_ptr<Database> database = Open();
        Session session(*database);
        // Rows added, changed and deleted through the old indexes, in every layout.
        ASSERT_EQ(Query(session, "INSERT INTO people VALUES (1000, 'Newcomer', 'Tokyo', "
                                 "CAST('2005-06-15' AS DATE), 1.50); "
                                 "UPDATE people SET city = 'Tokyo' WHERE id = 1; "
                                 "DELETE FROM people WHERE id = 42; "
                                 "INSERT INTO events VALUES (900, 'open', 1.0); "
                                 "UPDATE readings SET status = 'bad' WHERE sensor = 0 AND at < 50; "
                                 "INSERT INTO orders VALUES (300, 3, 'paid', 9.99, 'gift'); "
                                 "DELETE FROM orders WHERE id = 20; CALL add_event(901, 'call')"),
                  "");
        // A new index, in 3.0's format, on a table whose old indexes stay as they were.
        ASSERT_EQ(Query(session, "CREATE INDEX people_by_score ON people (score)"), "");
        EXPECT_EQ(Query(session, "SELECT id FROM people WHERE score = 1.50 ORDER BY id"),
                  "6; 1000");
        // 2.2.0's answers after the same changes (its shell, on a copy of the file).
        answers[0] = "294,220,10942.50,2000-06-15,2019-06-15";
        answers[1] = "77,12101";
        answers[3] = "";
        answers[4] = "16";
        answers[5] = "NULL,166,62125.5; call,1,NULL; close,167,62625.0; open,168,62375.5";
        answers[6] = "bad,106,3113.875; ok,394,12479.875";
        answers[7] = "open,115,17434.50,115; paid,60,8915.49,60; shipped,20,2880.00,20";
        answers[8] = "3,4.50,none; 37,55.50,none; 54,81.00,none; 71,106.50,none; "
                     "88,132.00,gift; 105,157.50,none; 122,183.00,none; 139,208.50,none; "
                     "156,234.00,gift; 173,259.50,none; 190,285.00,none; 300,9.99,gift";
        answers[9] = "77";
        ExpectAnswers(session, answers);
        ExpectIndexesSound(*database);
    }
    // All of it is in the file.
    std::unique_ptr<Database> reopened = Open();
    Session session(*reopened);
    ExpectAnswers(session, answers);
    ExpectIndexesSound(*reopened);
    EXPECT_EQ(Query(session, "SELECT id FROM people WHERE score = 1.50 ORDER BY id"), "6; 1000");
}

} // namespace
} // namespace mapsql
