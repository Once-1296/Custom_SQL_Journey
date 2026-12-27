// The server benchmark (Part 13): what group commit and Batch messages buy through mapsqld.
//
//     mapsql_server_bench [--dir DIR] [--seconds S] [--clients 1,4,16] [--rows N] [--json FILE]
//
// Commits: each of CLIENTS clients, on its own connection and thread, inserts one row per
// statement, each its own synced commit, for S seconds: against a server with group commit
// (one sync for every commit of a round) and one without (a sync per commit). SQLite (WAL,
// synchronous=FULL), with as many threads writing one file, is the embedded reference: it has
// no group commit, so its writers take turns at a sync each.
//
// Loading: N rows through a server, as a statement per row (a round trip each), as batches of
// 1,000 (one Batch message each), and as batches against a server from before 2.2, which has no
// Batch message (the client sends a statement per row inside a savepoint); with the embedded
// batch beside them.
//
// DIR (./mapsql_bench_data by default) must be on a real disk, not tmpfs.

#include "catalog/database.h"
#include "common/scram.h"
#include "mapsql.h"
#include "server/server.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sqlite3.h>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace
{

using Clock = std::chrono::steady_clock;

[[noreturn]] void Fail(const std::string &what)
{
    std::fprintf(stderr, "mapsql_server_bench: %s\n", what.c_str());
    std::exit(1);
}

struct Measurement
{
    std::string workload;
    std::string engine;
    std::string unit;
    double seconds = 0;
    std::int64_t operations = 0;
    double Rate() const { return seconds > 0 ? static_cast<double>(operations) / seconds : 0; }
};

std::string Format(double rate)
{
    char text[32];
    if (rate >= 1e6)
    {
        std::snprintf(text, sizeof(text), "%.2fM", rate / 1e6);
    }
    else if (rate >= 1e3)
    {
        std::snprintf(text, sizeof(text), "%.1fk", rate / 1e3);
    }
    else
    {
        std::snprintf(text, sizeof(text), "%.0f", rate);
    }
    return text;
}

void Remove(const std::filesystem::path &path)
{
    for (const char *suffix : {"", "-wal", "-shm", "-journal"})
    {
        std::filesystem::remove(path.string() + suffix);
    }
}

// A new database file with the table and the user bench (password bench, a superuser).
void MakeDatabase(const std::filesystem::path &path)
{
    Remove(path);
    mapsql::DatabaseOptions options;
    options.password_iterations = 1000; // logins aren't what is measured
    std::unique_ptr<mapsql::Database> database =
        mapsql::Database::OpenPath(path.string(), options).Value();
    if (!database->CreateUser({"bench", mapsql::MakeScramCredentials("bench", 1000).Value(), true})
             .IsOk() ||
        !database->Flush().IsOk())
    {
        Fail("can't make the database");
    }
}

// A server on a free port.
std::unique_ptr<mapsql::Server> Serve(const std::filesystem::path &path, bool group_commit,
                                      std::uint32_t features = mapsql::kFeatureBatch)
{
    mapsql::Server::Options options;
    options.path = path.string();
    options.port = 0;
    options.group_commit = group_commit;
    options.features = features;
    mapsql::Result<std::unique_ptr<mapsql::Server>> server = mapsql::Server::Start(options);
    if (!server.IsOk())
    {
        Fail("can't start the server: " + server.GetStatus().Message());
    }
    return std::move(server).Value();
}

mapsql_db *Login(const mapsql::Server &server)
{
    mapsql_db *db = nullptr;
    const std::string uri = "mapsql://bench@127.0.0.1:" + std::to_string(server.Port());
    if (mapsql_open(uri.c_str(), "bench", &db) != MAPSQL_OK)
    {
        Fail(std::string("can't log in: ") + mapsql_errmsg(db));
    }
    return db;
}

void Exec(mapsql_db *db, const char *sql)
{
    if (mapsql_exec(db, sql) != MAPSQL_OK)
    {
        Fail(std::string(sql) + ": " + mapsql_errmsg(db));
    }
}

mapsql_stmt *Prepare(mapsql_db *db, const char *sql)
{
    mapsql_stmt *stmt = nullptr;
    if (mapsql_prepare(db, sql, &stmt) != MAPSQL_OK)
    {
        Fail(std::string(sql) + ": " + mapsql_errmsg(db));
    }
    return stmt;
}

// ----- Commits ------------------------------------------------------------------------------

// Every client inserts rows with keys of its own until the time is up; the commits in all.
Measurement MapsqlCommits(const std::filesystem::path &path, int clients, double budget,
                          bool group_commit)
{
    MakeDatabase(path);
    std::unique_ptr<mapsql::Server> server = Serve(path, group_commit);
    {
        mapsql_db *setup = Login(*server);
        Exec(setup, "CREATE TABLE events (client BIGINT, n BIGINT, note TEXT, "
                    "PRIMARY KEY (client, n))");
        mapsql_close(setup);
    }
    std::vector<mapsql_db *> connections;
    for (int i = 0; i < clients; ++i)
    {
        connections.push_back(Login(*server));
    }
    std::atomic<std::int64_t> commits{0};
    std::atomic<bool> stop{false};
    std::vector<std::thread> threads;
    const Clock::time_point start = Clock::now();
    for (int i = 0; i < clients; ++i)
    {
        threads.emplace_back(
            [&, i]
            {
                mapsql_stmt *insert =
                    Prepare(connections[static_cast<std::size_t>(i)],
                            "INSERT INTO events VALUES (?, ?, 'a twenty-byte note..')");
                for (std::int64_t n = 0; !stop.load(); ++n)
                {
                    mapsql_bind_int64(insert, 1, i);
                    mapsql_bind_int64(insert, 2, n);
                    if (mapsql_step(insert) != MAPSQL_DONE)
                    {
                        Fail(std::string("insert: ") +
                             mapsql_errmsg(connections[static_cast<std::size_t>(i)]));
                    }
                    mapsql_reset(insert);
                    commits.fetch_add(1);
                }
                mapsql_finalize(insert);
            });
    }
    std::this_thread::sleep_for(std::chrono::duration<double>(budget));
    stop = true;
    for (std::thread &thread : threads)
    {
        thread.join();
    }
    const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
    for (mapsql_db *db : connections)
    {
        mapsql_close(db);
    }
    server.reset();
    Remove(path);
    return {std::to_string(clients) + (clients == 1 ? " client" : " clients") +
                ", a commit per row",
            group_commit ? "MapSQL server, group commit" : "MapSQL server, a sync per commit",
            "commits/s", seconds, commits.load()};
}

Measurement SqliteCommits(const std::filesystem::path &path, int clients, double budget)
{
    Remove(path);
    auto open = [&]
    {
        sqlite3 *db = nullptr;
        if (sqlite3_open(path.string().c_str(), &db) != SQLITE_OK)
        {
            Fail("can't open SQLite");
        }
        sqlite3_busy_timeout(db, 60'000);
        sqlite3_exec(db, "PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL", nullptr, nullptr,
                     nullptr);
        return db;
    };
    {
        sqlite3 *setup = open();
        sqlite3_exec(setup,
                     "CREATE TABLE events (client INTEGER, n INTEGER, note TEXT, "
                     "PRIMARY KEY (client, n))",
                     nullptr, nullptr, nullptr);
        sqlite3_close(setup);
    }
    std::atomic<std::int64_t> commits{0};
    std::atomic<bool> stop{false};
    std::vector<std::thread> threads;
    const Clock::time_point start = Clock::now();
    for (int i = 0; i < clients; ++i)
    {
        threads.emplace_back(
            [&, i]
            {
                sqlite3 *db = open();
                sqlite3_stmt *insert = nullptr;
                sqlite3_prepare_v2(db, "INSERT INTO events VALUES (?, ?, 'a twenty-byte note..')",
                                   -1, &insert, nullptr);
                for (std::int64_t n = 0; !stop.load(); ++n)
                {
                    sqlite3_bind_int64(insert, 1, i);
                    sqlite3_bind_int64(insert, 2, n);
                    if (sqlite3_step(insert) != SQLITE_DONE)
                    {
                        Fail(std::string("SQLite insert: ") + sqlite3_errmsg(db));
                    }
                    sqlite3_reset(insert);
                    commits.fetch_add(1);
                }
                sqlite3_finalize(insert);
                sqlite3_close(db);
            });
    }
    std::this_thread::sleep_for(std::chrono::duration<double>(budget));
    stop = true;
    for (std::thread &thread : threads)
    {
        thread.join();
    }
    const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
    Remove(path);
    return {std::to_string(clients) + (clients == 1 ? " client" : " clients") +
                ", a commit per row",
            "SQLite " SQLITE_VERSION ", a thread per client", "commits/s", seconds, commits.load()};
}

// ----- Loading ------------------------------------------------------------------------------

enum class Load
{
    kStatementPerRow, // one transaction, a statement (a round trip) per row
    kBatches,         // batches of 1,000, a commit each
};

Measurement LoadRows(mapsql_db *db, std::int64_t rows, Load how, std::string engine)
{
    Exec(db, "CREATE TABLE items (id BIGINT PRIMARY KEY, name TEXT, price DOUBLE)");
    mapsql_stmt *insert = Prepare(db, "INSERT INTO items VALUES (?, ?, ?)");
    const Clock::time_point start = Clock::now();
    if (how == Load::kStatementPerRow)
    {
        Exec(db, "BEGIN");
    }
    for (std::int64_t id = 1; id <= rows; ++id)
    {
        const std::string name = "item " + std::to_string(id);
        mapsql_bind_int64(insert, 1, id);
        mapsql_bind_text(insert, 2, name.data(), static_cast<int>(name.size()));
        mapsql_bind_double(insert, 3, static_cast<double>(id % 1000) / 4);
        if (how == Load::kStatementPerRow)
        {
            if (mapsql_step(insert) != MAPSQL_DONE)
            {
                Fail(std::string("insert: ") + mapsql_errmsg(db));
            }
            mapsql_reset(insert);
            continue;
        }
        mapsql_add_batch(insert);
        if (id % 1000 == 0 || id == rows)
        {
            if (mapsql_run_batch(insert) != MAPSQL_DONE)
            {
                Fail(std::string("batch: ") + mapsql_errmsg(db));
            }
        }
    }
    if (how == Load::kStatementPerRow)
    {
        Exec(db, "COMMIT");
    }
    const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
    mapsql_finalize(insert);
    return {how == Load::kStatementPerRow ? "load, a statement per row (one transaction)"
                                          : "load, batches of 1,000 (a commit each)",
            std::move(engine), "rows/s", seconds, rows};
}

Measurement ServerLoad(const std::filesystem::path &path, std::int64_t rows, Load how,
                       std::uint32_t features)
{
    MakeDatabase(path);
    std::unique_ptr<mapsql::Server> server = Serve(path, true, features);
    mapsql_db *db = Login(*server);
    Measurement measured = LoadRows(
        db, rows, how,
        features == 0 ? "MapSQL server from before 2.2 (no Batch message)" : "MapSQL server");
    mapsql_close(db);
    server.reset();
    Remove(path);
    return measured;
}

Measurement EmbeddedLoad(const std::filesystem::path &path, std::int64_t rows, Load how)
{
    Remove(path);
    mapsql_db *db = nullptr;
    if (mapsql_open(("file:" + path.string()).c_str(), nullptr, &db) != MAPSQL_OK)
    {
        Fail("can't open the file");
    }
    Measurement measured = LoadRows(db, rows, how, "MapSQL embedded");
    mapsql_close(db);
    Remove(path);
    return measured;
}

std::string Escape(const std::string &text)
{
    std::string out;
    for (const char c : text)
    {
        if (c == '"' || c == '\\')
        {
            out += '\\';
        }
        out += c;
    }
    return out;
}

} // namespace

int main(int argc, char **argv)
{
    std::filesystem::path dir = std::filesystem::current_path() / "mapsql_bench_data";
    double budget = 5.0;
    std::vector<int> client_counts = {1, 4, 16};
    std::int64_t rows = 100'000;
    std::string json_path;
    for (int i = 1; i + 1 < argc; i += 2)
    {
        const std::string option = argv[i];
        const std::string value = argv[i + 1];
        if (option == "--dir")
        {
            dir = value;
        }
        else if (option == "--seconds")
        {
            budget = std::stod(value);
        }
        else if (option == "--rows")
        {
            rows = std::stoll(value);
        }
        else if (option == "--json")
        {
            json_path = value;
        }
        else if (option == "--clients")
        {
            client_counts.clear();
            std::stringstream list(value);
            for (std::string item; std::getline(list, item, ',');)
            {
                client_counts.push_back(std::stoi(item));
            }
        }
        else
        {
            Fail("unknown option " + option);
        }
    }
    std::filesystem::create_directories(dir);
    const std::filesystem::path path = dir / "server_bench.db";
    std::vector<Measurement> measurements;
    auto record = [&](Measurement measurement)
    {
        std::fprintf(stderr, "%s, %s: %s %s\n", measurement.workload.c_str(),
                     measurement.engine.c_str(), Format(measurement.Rate()).c_str(),
                     measurement.unit.c_str());
        measurements.push_back(std::move(measurement));
    };
    for (const int clients : client_counts)
    {
        record(MapsqlCommits(path, clients, budget, true));
        record(MapsqlCommits(path, clients, budget, false));
        record(SqliteCommits(path, clients, budget));
    }
    record(ServerLoad(path, rows, Load::kStatementPerRow, mapsql::kFeatureBatch));
    record(ServerLoad(path, rows, Load::kBatches, mapsql::kFeatureBatch));
    record(ServerLoad(path, rows, Load::kBatches, 0));
    record(EmbeddedLoad(path, rows, Load::kBatches));

    std::printf("| Workload | Engine | Rate |\n|---|---|---:|\n");
    for (const Measurement &m : measurements)
    {
        std::printf("| %s | %s | %s %s |\n", m.workload.c_str(), m.engine.c_str(),
                    Format(m.Rate()).c_str(), m.unit.c_str());
    }
    if (!json_path.empty())
    {
        std::ofstream json(json_path);
        json << "[\n";
        for (std::size_t i = 0; i < measurements.size(); ++i)
        {
            const Measurement &m = measurements[i];
            json << "  {\"suite\": \"server\", \"rows\": " << rows << ", \"engine\": \""
                 << Escape(m.engine) << "\", \"workload\": \"" << Escape(m.workload)
                 << "\", \"unit\": \"" << m.unit << "\", \"seconds\": " << m.seconds
                 << ", \"operations\": " << m.operations << ", \"rate\": " << m.Rate() << "}"
                 << (i + 1 < measurements.size() ? ",\n" : "\n");
        }
        json << "]\n";
    }
    return 0;
}
