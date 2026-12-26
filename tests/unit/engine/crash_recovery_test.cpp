// Part 9's "done when": a crash injected at every I/O point recovers to exactly the committed
// transactions.
//
// A workload of transactions runs once without faults, recording the database as each one leaves
// it. Then, for every I/O operation the workload does (reads, writes, syncs, truncates, sizes, on
// the database file and its log alike), it runs again on a fresh database that loses power at that
// operation: everything after it fails, and each sector written since its file's last sync keeps
// or loses its change by chance. Reopening must give the state after the last transaction whose
// COMMIT returned, or after the one in flight (whose commit may have reached the disk before the
// power did), and nothing else; some runs crash again during recovery, which must not matter.

#include "catalog/database.h"
#include "engine/session.h"
#include "support/fault_injecting_file.h"
#include "support/random.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <iostream>
#include <memory>
#include <random>
#include <string>
#include <vector>

namespace mapsql
{
namespace
{

using test::FaultInjectingFile;

// Each is a transaction: a statement that commits by itself, or BEGIN ... COMMIT (or ROLLBACK).
const std::vector<std::string> kWorkload = {
    "CREATE TABLE items (id INTEGER PRIMARY KEY, name TEXT NOT NULL, price INTEGER)",
    "INSERT INTO items VALUES (1, 'apple', 3), (2, 'pear', 4), (3, 'plum', 5)",
    "BEGIN; UPDATE items SET price = price + 1; INSERT INTO items VALUES (4, 'fig', 9); COMMIT",
    "BEGIN; DELETE FROM items; ROLLBACK",
    "CREATE INDEX items_name ON items (name)",
    "FOR i IN 10 TO 300 DO INSERT INTO items VALUES (i, 'item number ' || CAST(i AS TEXT), i % 7); "
    "END FOR",
    "BEGIN; DELETE FROM items WHERE id % 3 = 0; SAVEPOINT s; UPDATE items SET name = 'x'; "
    "ROLLBACK TO s; UPDATE items SET price = 0 WHERE id < 50; COMMIT",
    "CREATE TABLE notes (id INTEGER, body TEXT) USING COLUMN",
    "INSERT INTO notes SELECT id, name FROM items WHERE id > 200",
    "ALTER TABLE items ADD COLUMN stock INTEGER DEFAULT 1",
    "BEGIN; TRY INSERT INTO items VALUES (1, 'again', 1, 1); CATCH UPDATE notes SET body = 'no'; "
    "END TRY; COMMIT",
    "CREATE USER visitor",
    "DROP TABLE notes",
    "VACUUM", // moves what is left to the front, and the file shrinks at the checkpoint
    "UPDATE items SET stock = id WHERE id > 150",
    "BEGIN; DELETE FROM items WHERE id > 100; VACUUM; ROLLBACK",
    "BEGIN; DELETE FROM items WHERE id > 250; VACUUM items; COMMIT",
    "INSERT INTO items VALUES (1000, 'after the vacuum', 1, 1)",
};

DatabaseOptions Options()
{
    DatabaseOptions options;
    options.page_size = 512;        // more pages, so more I/O points
    options.cache_pages = 8;        // changed pages go to the log mid-transaction
    options.checkpoint_frames = 24; // checkpoints and restarts of the log happen too
    options.password_iterations = 1000;
    return options;
}

// Everything a query can see, as text: each table's rows (sorted) and indexes, and the users.
std::string Dump(Database &database)
{
    Session session(database);
    std::string dump;
    const auto rows = [&](const std::string &sql, bool use_indexes = true)
    {
        session.SetUseIndexes(use_indexes);
        Result<std::vector<StatementResult>> results = session.Run(sql);
        EXPECT_TRUE(results.IsOk()) << sql << ": " << results.GetStatus();
        std::vector<std::string> lines;
        if (results.IsOk())
        {
            for (const std::vector<Value> &row : results->back().rows)
            {
                std::string line;
                for (const Value &value : row)
                {
                    line += value.ToString() + "|";
                }
                lines.push_back(std::move(line));
            }
        }
        std::sort(lines.begin(), lines.end());
        return lines;
    };
    for (const std::string &table : rows("SHOW TABLES"))
    {
        const std::string name = table.substr(0, table.find('|'));
        dump += "table " + name + "\n";
        for (const std::string &line : rows("SELECT * FROM " + name))
        {
            dump += "  " + line + "\n";
        }
        for (const std::string &line : rows("SHOW INDEXES FROM " + name))
        {
            dump += "  index " + line + "\n";
        }
    }
    for (const UserSchema *user : database.Users())
    {
        dump += "user " + user->name + "\n";
    }
    // The indexes must agree with the rows they index.
    if (dump.find("table items\n") != std::string::npos)
    {
        const std::string query =
            "SELECT id, name FROM items WHERE id >= 2 AND id < 120 AND name >= 'item number 5'";
        EXPECT_EQ(rows(query, true), rows(query, false)) << "an index disagrees with its table";
    }
    return dump;
}

// A database and its log that can lose power.
struct Disk
{
    std::shared_ptr<MemoryFile::Bytes> db = std::make_shared<MemoryFile::Bytes>();
    std::shared_ptr<MemoryFile::Bytes> wal = std::make_shared<MemoryFile::Bytes>();
    std::shared_ptr<FaultInjectingFile> db_file;
    std::shared_ptr<FaultInjectingFile> wal_file;

    std::unique_ptr<File> Db()
    {
        db_file = std::make_shared<FaultInjectingFile>(std::make_unique<MemoryFile>(db));
        return std::make_unique<test::SharedFile>(db_file);
    }
    std::unique_ptr<File> Wal()
    {
        wal_file = std::make_shared<FaultInjectingFile>(std::make_unique<MemoryFile>(wal));
        return std::make_unique<test::SharedFile>(wal_file);
    }
    void CrashAfter(std::uint64_t operations)
    {
        auto countdown = std::make_shared<std::uint64_t>(operations);
        db_file->CrashAfter(countdown);
        wal_file->CrashAfter(countdown);
    }
    void LosePower(std::mt19937_64 &rng)
    {
        db_file->FailEverything();
        wal_file->FailEverything();
        ASSERT_TRUE(db_file->SimulateCrash(&rng).IsOk());
        ASSERT_TRUE(wal_file->SimulateCrash(&rng).IsOk());
    }
    std::uint64_t Operations() const
    {
        std::uint64_t total = 0;
        for (const auto *file : {db_file.get(), wal_file.get()})
        {
            for (int op = 0; op < 5; ++op)
            {
                total += file->OperationCount(static_cast<test::FileOperation>(op));
            }
        }
        return total;
    }
};

// Runs the workload until a transaction fails, returning how many succeeded.
std::size_t RunWorkload(Database &database)
{
    Session session(database);
    for (std::size_t i = 0; i < kWorkload.size(); ++i)
    {
        if (!session.Run(kWorkload[i]).IsOk())
        {
            return i;
        }
    }
    return kWorkload.size();
}

TEST(CrashRecoveryTest, ACrashAtEveryIoPointRecoversExactlyTheCommittedTransactions)
{
    // The states the workload goes through, and how much I/O it does.
    std::vector<std::string> states;
    std::uint64_t operations = 0;
    {
        Disk disk;
        std::unique_ptr<Database> database =
            Database::Create(disk.Db(), disk.Wal(), Options()).Value();
        states.push_back(Dump(*database));
        Session session(*database);
        for (const std::string &transaction : kWorkload)
        {
            const std::uint64_t start = disk.Operations();
            const Result<std::vector<StatementResult>> results = session.Run(transaction);
            ASSERT_TRUE(results.IsOk()) << transaction << ": " << results.GetStatus();
            operations += disk.Operations() - start;
            states.push_back(Dump(*database)); // its reads aren't the workload's
        }
    }
    ASSERT_GT(operations, 500u) << "the workload should do plenty of I/O";

    // Every point is tried at MAPSQL_TEST_SCALE=1000 (the done-when run, in a release build);
    // smaller scales try evenly spaced ones, from an offset the seed picks.
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    const std::uint64_t scale = std::max<std::uint64_t>(1, test::TestScale());
    const std::uint64_t stride = std::max<std::uint64_t>(1, operations / (100 * scale));
    std::cout << "crash points: " << operations + 1 << ", trying every " << stride << "\n";
    for (std::uint64_t crash = seed % stride; crash <= operations; crash += stride)
    {
        SCOPED_TRACE("crash after " + std::to_string(crash) + " of " + std::to_string(operations) +
                     " I/O operations");
        std::mt19937_64 rng(seed + crash);
        Disk disk;
        std::size_t committed = 0;
        {
            std::unique_ptr<Database> database =
                Database::Create(disk.Db(), disk.Wal(), Options()).Value();
            disk.CrashAfter(crash);
            committed = RunWorkload(*database);
        }
        disk.LosePower(rng);
        // Now and then the power goes again while recovery runs.
        if (crash % 5 == 0)
        {
            std::unique_ptr<File> db = disk.Db();
            std::unique_ptr<File> wal = disk.Wal();
            disk.CrashAfter(crash % 37);
            static_cast<void>(Database::Open(std::move(db), std::move(wal), Options()));
            disk.LosePower(rng);
        }
        Result<std::unique_ptr<Database>> reopened =
            Database::Open(disk.Db(), disk.Wal(), Options());
        ASSERT_TRUE(reopened.IsOk()) << reopened.GetStatus();
        const std::string recovered = Dump(**reopened);
        const bool before = recovered == states[committed];
        const bool after = committed < kWorkload.size() && recovered == states[committed + 1];
        ASSERT_TRUE(before || after)
            << committed << " transactions committed, but the database recovered to\n"
            << recovered;
        // And it works: a new transaction commits on top.
        Session session(**reopened);
        ASSERT_TRUE(session.Run("CREATE TABLE after_crash (x INTEGER)").IsOk());
    }
}

} // namespace
} // namespace mapsql
