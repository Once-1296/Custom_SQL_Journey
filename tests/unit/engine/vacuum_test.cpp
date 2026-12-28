// Files MapSQL 2.0.0 wrote (tests/data/v2_0_0_shop.db) keep their tables' wide records: they open,
// read and change as they are, and VACUUM writes them again as compact records, rows, indexes and
// constraints unchanged. Tables made since use compact records from the start.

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

RecordVersion RecordsOf(Database &database, const std::string &table)
{
    return database.FindTable(table)->Store().GetRecordVersion();
}

class VacuumTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        // A file for each test: ctest runs them side by side.
        path_ =
            std::filesystem::temp_directory_path() /
            ("mapsql_vacuum_" +
             std::string(::testing::UnitTest::GetInstance()->current_test_info()->name()) + ".db");
        std::filesystem::remove(path_);
        std::filesystem::copy_file(
            std::filesystem::path(MAPSQL_SOURCE_DIR) / "tests/data/v2_0_0_shop.db", path_);
    }
    void TearDown() override
    {
        std::filesystem::remove(path_);
        std::filesystem::remove(path_.string() + "-wal");
    }

    std::unique_ptr<Database> Open() { return Database::OpenPath(path_.string()).Value(); }

    // What the file holds, read through every column, the overflowing note and the index.
    static std::string Contents(Session &session)
    {
        return Query(session, "SELECT count(*), count(email), count(note), sum(length(note)),"
                              " count(city) FROM customers") +
               " | " +
               Query(session, "SELECT id, name, email, city, note FROM customers"
                              " WHERE id IN (0, 3, 98) ORDER BY id") +
               " | " + Query(session, "SELECT count(*) FROM customers WHERE city = 'Tokyo'") +
               " | " + Query(session, "SELECT length(note) FROM customers WHERE id = 7") + " | " +
               Query(session, "SELECT * FROM events ORDER BY at");
    }

    std::filesystem::path path_;
};

const std::string kShop =
    "196,178,130,3963,160 | 0,Customer 0,NULL,Mumbai,NULL; 3,Customer 3,c3@example.com,Tokyo,NULL;"
    " 98,Customer 98,c98@example.com,Tokyo,note 98 | 40 | 3000 | 1,open; 2,close; 3,NULL";

TEST_F(VacuumTest, AVersionTwoFileReadsAndChangesWithItsWideRecords)
{
    std::unique_ptr<Database> database = Open();
    Session session(*database);
    // Opening the file marks its catalog as the current version (4), which MapSQL 2.x refuses to
    // open ("the database file is from a newer MapSQL") rather than misread a compact record or
    // leave a B+tree node's key-length hint wrong.
    EXPECT_EQ(database->GetSetting("catalog_version"), "4");
    EXPECT_EQ(RecordsOf(*database, "customers"), RecordVersion::kWide);
    EXPECT_EQ(Contents(session), kShop);
    EXPECT_EQ(Query(session, "INSERT INTO customers VALUES (500, 'New', NULL, 'Tokyo', 'hi')"), "");
    EXPECT_EQ(Query(session, "UPDATE customers SET note = 'changed' WHERE id = 3"), "");
    EXPECT_EQ(Query(session, "SELECT id, note FROM customers WHERE city = 'Tokyo' AND id IN (3, "
                             "500) ORDER BY id"),
              "3,changed; 500,hi");
    EXPECT_EQ(RecordsOf(*database, "customers"), RecordVersion::kWide);
    // A table made now uses compact records beside the old ones.
    EXPECT_EQ(Query(session, "CREATE TABLE notes (id BIGINT, body TEXT)"), "");
    EXPECT_EQ(RecordsOf(*database, "notes"), RecordVersion::kCompact);
}

TEST_F(VacuumTest, VacuumWritesEveryTableAgainAsCompactRecords)
{
    {
        std::unique_ptr<Database> database = Open();
        Session session(*database);
        const Result<std::vector<StatementResult>> vacuumed = session.Run("VACUUM");
        ASSERT_TRUE(vacuumed.IsOk()) << vacuumed.GetStatus();
        EXPECT_EQ(vacuumed->back().text, "VACUUM 2");
        EXPECT_EQ(RecordsOf(*database, "customers"), RecordVersion::kCompact);
        EXPECT_EQ(Contents(session), kShop);
    }
    // The new records are what the file keeps.
    std::unique_ptr<Database> reopened = Open();
    Session session(*reopened);
    EXPECT_EQ(RecordsOf(*reopened, "customers"), RecordVersion::kCompact);
    EXPECT_EQ(Contents(session), kShop);
    // The key and the index still hold.
    EXPECT_EQ(Query(session, "INSERT INTO customers VALUES (3, 'Again', NULL, NULL, NULL)"),
              "error: rows of customers would share (id) = (3), which the PRIMARY KEY "
              "customers_pkey forbids");
    EXPECT_EQ(Query(session, "EXPLAIN SELECT id FROM customers WHERE city = 'Paris'")
                      .find("customers_city") != std::string::npos,
              true);
}

TEST_F(VacuumTest, VacuumCanNameOneTable)
{
    std::unique_ptr<Database> database = Open();
    Session session(*database);
    EXPECT_EQ(Query(session, "VACUUM customers"), "");
    EXPECT_EQ(RecordsOf(*database, "customers"), RecordVersion::kCompact);
    EXPECT_EQ(Query(session, "VACUUM missing"), "error: there is no table missing");
    EXPECT_EQ(Contents(session), kShop);
}

TEST_F(VacuumTest, OnlySuperusersVacuum)
{
    std::unique_ptr<Database> database = Open();
    Session session(*database);
    ASSERT_EQ(Query(session, "CREATE USER clerk; GRANT SELECT ON customers TO clerk"), "");
    database->SetUser("clerk");
    EXPECT_EQ(Query(session, "VACUUM").rfind("error: ", 0), 0u);
    EXPECT_EQ(RecordsOf(*database, "customers"), RecordVersion::kWide);
}

TEST_F(VacuumTest, VacuumGivesTheFreedSpaceBack)
{
    // Rows deleted, a table dropped: VACUUM moves what is left to the front of the file and
    // the file ends after it.
    std::uintmax_t full = 0;
    {
        std::unique_ptr<Database> database = Open();
        Session session(*database);
        ASSERT_EQ(Query(session, "CREATE TABLE log (id BIGINT PRIMARY KEY, line TEXT); FOR i IN 1 "
                                 "TO 20000 DO INSERT INTO log VALUES (i, 'line number ' || "
                                 "CAST(i AS TEXT)); END FOR"),
                  "");
        ASSERT_EQ(Query(session, "DELETE FROM log WHERE id > 2000"), "");
        ASSERT_TRUE(database->Flush().IsOk());
        full = database->GetPager().PageCount();
        const Result<std::vector<StatementResult>> vacuumed = session.Run("VACUUM");
        ASSERT_TRUE(vacuumed.IsOk()) << vacuumed.GetStatus();
        EXPECT_LT(database->GetPager().PageCount() * 2, full);
        EXPECT_EQ(Contents(session), kShop);
        EXPECT_EQ(Query(session, "SELECT count(*), max(id) FROM log"), "2000,2000");
    }
    EXPECT_LT(std::filesystem::file_size(path_) * 2, full * 4096);
    std::unique_ptr<Database> reopened = Open();
    Session session(*reopened);
    EXPECT_EQ(Contents(session), kShop);
    EXPECT_EQ(Query(session, "SELECT count(*), sum(id) FROM log WHERE id > 1990"), "10,19955");
}

} // namespace
} // namespace mapsql
