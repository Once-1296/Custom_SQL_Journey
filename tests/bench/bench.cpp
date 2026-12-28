// The master benchmark: the same workloads on MapSQL (through its C API, in each built-in layout)
// and on SQLite (through its C API), at several table sizes, on files with the same durability:
// MapSQL syncs its write-ahead log at every commit, and SQLite runs in WAL mode with
// synchronous=FULL, which does the same. Every engine must also compute the same answers, so the
// benchmark doubles as one more comparison test.
//
//     mapsql_bench [--scales 10000,100000,1000000] [--dir DIR] [--json FILE] [--seconds S]
//                  [--engines row,column,pax,sqlite] [--suite main|wide|timeseries]
//
// Built with MAPSQL_BENCH_RIVALS=ON it also runs DuckDB (the system's libduckdb) and PostgreSQL
// (a throwaway cluster through libpq), each on one core and on all of them: the engines
// duckdb-1, duckdb, postgres-1 and postgres. The engine sqlite-rowid is SQLite with its fastest
// key (INTEGER PRIMARY KEY, the row id) instead of the BIGINT PRIMARY KEY every engine gets.
//
// The main suite is a narrow sales table under every kind of workload. The wide suite is what a
// layout map is for: a 48-column orders table whose 8 hot columns are read and changed by key
// while analytics scan two of them, beside 40 wide columns that are seldom read; its engines are
// row, column, hybrid (the hot columns in one row-format group, the rest in another) and SQLite.
// The timeseries suite is events arriving in time order (logs, metrics, readings): windows of
// time, a report per sensor and a retention delete, with a zone map on the time in MapSQL (row
// and column layouts) and a B-tree index on it in SQLite.
//
// DIR (./mapsql_bench_data by default) must be on a real disk, not tmpfs.
//
// Prints a Markdown table per scale; --json writes every measurement for docs/results.

#include "mapsql.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <sqlite3.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifdef MAPSQL_BENCH_POSTGRES
#include <libpq-fe.h>
#include <unistd.h>
#endif
#ifdef MAPSQL_BENCH_DUCKDB
// The benchmark reads results through duckdb_value_double, which casts any type (HUGEINT sums,
// DECIMALs, BIGINT counts) to a double; DuckDB marks that family deprecated.
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#include <duckdb.h>
#endif

namespace
{

using Clock = std::chrono::steady_clock;

[[noreturn]] void Fail(const std::string &what)
{
    std::fprintf(stderr, "mapsql_bench: %s\n", what.c_str());
    std::exit(1);
}

// ----- Engines ------------------------------------------------------------------------------

// A prepared statement: bind integers, doubles and text, run it, and read the first value of the
// first row (as a double), which the benchmark compares across engines.
class Statement
{
public:
    virtual ~Statement() = default;
    virtual void Int(int index, std::int64_t value) = 0;
    virtual void Double(int index, double value) = 0;
    virtual void Text(int index, const std::string &value) = 0;
    // Runs it to the end; the first column of the first row, if there was one.
    virtual std::optional<double> Run() = 0;
    // Each engine's fastest way to run it for many rows: MapSQL adds the row to a batch
    // (mapsql_add_batch) and Flush runs it; SQLite, which has no batches, runs it now.
    virtual void Add() = 0;
    virtual void Flush() = 0;
};

class Engine
{
public:
    virtual ~Engine() = default;
    virtual std::string Name() const = 0;
    // row, column, pax or hybrid for MapSQL; sqlite.
    virtual std::string Layout() const = 0;
    // The words a CREATE TABLE ends with to pick this engine's storage.
    virtual std::string TableSuffix() const = 0;
    virtual void Exec(const std::string &sql) = 0;
    virtual std::unique_ptr<Statement> Prepare(const std::string &sql) = 0;
};

class MapsqlStatement final : public Statement
{
public:
    MapsqlStatement(mapsql_db *db, mapsql_stmt *stmt) : db_(db), stmt_(stmt) {}
    ~MapsqlStatement() override { mapsql_finalize(stmt_); }

    void Int(int index, std::int64_t value) override { mapsql_bind_int64(stmt_, index, value); }
    void Double(int index, double value) override { mapsql_bind_double(stmt_, index, value); }
    void Text(int index, const std::string &value) override
    {
        mapsql_bind_text(stmt_, index, value.data(), static_cast<int>(value.size()));
    }
    std::optional<double> Run() override
    {
        std::optional<double> first;
        int code = 0;
        while ((code = mapsql_step(stmt_)) == MAPSQL_ROW)
        {
            if (!first && mapsql_column_count(stmt_) > 0 && !mapsql_column_is_null(stmt_, 0))
            {
                first = mapsql_column_double(stmt_, 0);
            }
        }
        if (code != MAPSQL_DONE)
        {
            Fail(std::string("MapSQL: ") + mapsql_errmsg(db_));
        }
        mapsql_reset(stmt_);
        return first;
    }
    void Add() override { mapsql_add_batch(stmt_); }
    void Flush() override
    {
        if (mapsql_run_batch(stmt_) != MAPSQL_DONE)
        {
            Fail(std::string("MapSQL: ") + mapsql_errmsg(db_));
        }
        mapsql_reset(stmt_);
    }

private:
    mapsql_db *db_;
    mapsql_stmt *stmt_;
};

class Mapsql final : public Engine
{
public:
    Mapsql(const std::string &path, std::string layout) : layout_(std::move(layout))
    {
        if (mapsql_open(("file:" + path).c_str(), nullptr, &db_) != MAPSQL_OK)
        {
            Fail(std::string("can't open MapSQL: ") + mapsql_errmsg(db_));
        }
    }
    ~Mapsql() override { mapsql_close(db_); }

    std::string Name() const override { return "MapSQL " + layout_; }
    std::string Layout() const override { return layout_; }
    std::string TableSuffix() const override
    {
        return layout_ == "row" ? ""
                                : " USING " + std::string(layout_ == "column" ? "COLUMN" : "PAX");
    }
    void Exec(const std::string &sql) override
    {
        if (mapsql_exec(db_, sql.c_str()) != MAPSQL_OK)
        {
            Fail("MapSQL: " + sql + ": " + mapsql_errmsg(db_));
        }
    }
    std::unique_ptr<Statement> Prepare(const std::string &sql) override
    {
        mapsql_stmt *stmt = nullptr;
        if (mapsql_prepare(db_, sql.c_str(), &stmt) != MAPSQL_OK)
        {
            Fail("MapSQL: " + sql + ": " + mapsql_errmsg(db_));
        }
        return std::make_unique<MapsqlStatement>(db_, stmt);
    }

private:
    std::string layout_;
    mapsql_db *db_ = nullptr;
};

class SqliteStatement final : public Statement
{
public:
    SqliteStatement(sqlite3 *db, sqlite3_stmt *stmt) : db_(db), stmt_(stmt) {}
    ~SqliteStatement() override { sqlite3_finalize(stmt_); }

    void Int(int index, std::int64_t value) override { sqlite3_bind_int64(stmt_, index, value); }
    void Double(int index, double value) override { sqlite3_bind_double(stmt_, index, value); }
    void Text(int index, const std::string &value) override
    {
        sqlite3_bind_text(stmt_, index, value.data(), static_cast<int>(value.size()),
                          SQLITE_TRANSIENT);
    }
    std::optional<double> Run() override
    {
        std::optional<double> first;
        int code = 0;
        while ((code = sqlite3_step(stmt_)) == SQLITE_ROW)
        {
            if (!first && sqlite3_column_count(stmt_) > 0 &&
                sqlite3_column_type(stmt_, 0) != SQLITE_NULL)
            {
                first = sqlite3_column_double(stmt_, 0);
            }
        }
        if (code != SQLITE_DONE)
        {
            Fail(std::string("SQLite: ") + sqlite3_errmsg(db_));
        }
        sqlite3_reset(stmt_);
        return first;
    }

    void Add() override { Run(); }
    void Flush() override {}

private:
    sqlite3 *db_;
    sqlite3_stmt *stmt_;
};

class Sqlite final : public Engine
{
public:
    // `rowid`: declare BIGINT PRIMARY KEY columns as INTEGER PRIMARY KEY, SQLite's fastest key,
    // which is the row id itself, so a lookup searches one B-tree instead of two.
    explicit Sqlite(const std::string &path, bool rowid = false) : rowid_(rowid)
    {
        if (sqlite3_open(path.c_str(), &db_) != SQLITE_OK)
        {
            Fail("can't open SQLite");
        }
        Exec("PRAGMA journal_mode = WAL; PRAGMA synchronous = FULL");
    }
    ~Sqlite() override { sqlite3_close(db_); }

    std::string Name() const override
    {
        return std::string("SQLite ") + sqlite3_libversion() + (rowid_ ? ", INTEGER key" : "");
    }
    std::string Layout() const override { return "sqlite"; }
    std::string TableSuffix() const override { return ""; }
    void Exec(const std::string &statement) override
    {
        std::string sql = statement;
        if (const std::size_t at = sql.find("BIGINT PRIMARY KEY");
            rowid_ && at != std::string::npos && sql.starts_with("CREATE TABLE"))
        {
            sql.replace(at, 6, "INTEGER");
        }
        char *error = nullptr;
        if (sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, &error) != SQLITE_OK)
        {
            Fail("SQLite: " + sql + ": " + (error != nullptr ? error : "?"));
        }
    }
    std::unique_ptr<Statement> Prepare(const std::string &sql) override
    {
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK)
        {
            Fail("SQLite: " + sql + ": " + sqlite3_errmsg(db_));
        }
        return std::make_unique<SqliteStatement>(db_, stmt);
    }

private:
    sqlite3 *db_ = nullptr;
    bool rowid_ = false;
};

#if defined(MAPSQL_BENCH_DUCKDB) || defined(MAPSQL_BENCH_POSTGRES)
// The cores the parallel variants of DuckDB and PostgreSQL may use.
int Cores()
{
    return static_cast<int>(std::max(1u, std::thread::hardware_concurrency()));
}
#endif

#ifdef MAPSQL_BENCH_POSTGRES

// A throwaway PostgreSQL cluster: initdb into DIR/postgres, a Unix socket in a short temporary
// directory (socket paths are limited to 107 bytes), no TCP, durability as shipped (fsync and
// synchronous_commit on), 64 MB of shared buffers to match MapSQL's and SQLite's caches, and
// room for one parallel worker per core. It is stopped and deleted when the benchmark ends.
class PostgresCluster
{
public:
    static PostgresCluster &Get(const std::filesystem::path &dir)
    {
        static std::unique_ptr<PostgresCluster> cluster;
        if (!cluster)
        {
            cluster.reset(new PostgresCluster(dir));
        }
        return *cluster;
    }

    ~PostgresCluster()
    {
        Run("pg_ctl -D " + Quote(data_.string()) + " -m fast -w stop > /dev/null");
        std::filesystem::remove_all(data_);
        std::filesystem::remove_all(socket_);
    }

    std::string Conninfo(const std::string &database) const
    {
        return "host=" + socket_.string() + " port=" + std::to_string(kPort) +
               " user=bench dbname=" + database;
    }

    // A fresh database for one engine's run.
    std::string CreateDatabase()
    {
        const std::string name = "bench_" + std::to_string(++databases_);
        Admin("CREATE DATABASE " + name);
        return name;
    }
    void DropDatabase(const std::string &name) { Admin("DROP DATABASE IF EXISTS " + name); }

private:
    static constexpr int kPort = 54329;

    explicit PostgresCluster(const std::filesystem::path &dir)
        : data_(std::filesystem::absolute(dir) / "postgres"),
          socket_(std::filesystem::temp_directory_path() /
                  ("mapsql-bench-pg-" + std::to_string(::getpid())))
    {
        std::filesystem::remove_all(data_);
        std::filesystem::create_directories(socket_);
        Run("initdb -D " + Quote(data_.string()) +
            " -A trust -U bench -E UTF8 --locale=C > /dev/null");
        const int cores = Cores();
        Run("pg_ctl -D " + Quote(data_.string()) + " -l " + Quote((data_ / "log").string()) +
            " -w -o \"-k " + socket_.string() + " -p " + std::to_string(kPort) +
            " -c listen_addresses='' -c shared_buffers=64MB -c max_worker_processes=" +
            std::to_string(cores + 4) + " -c max_parallel_workers=" + std::to_string(cores) +
            "\" start > /dev/null");
    }

    static std::string Quote(const std::string &text) { return "'" + text + "'"; }
    static void Run(const std::string &command)
    {
        if (std::system(command.c_str()) != 0)
        {
            Fail("PostgreSQL: " + command + " failed");
        }
    }
    void Admin(const std::string &sql) const
    {
        PGconn *conn = PQconnectdb(Conninfo("postgres").c_str());
        PGresult *result = PQexec(conn, sql.c_str());
        const bool ok = PQresultStatus(result) == PGRES_COMMAND_OK;
        const std::string error = PQerrorMessage(conn);
        PQclear(result);
        PQfinish(conn);
        if (!ok)
        {
            Fail("PostgreSQL: " + sql + ": " + error);
        }
    }

    std::filesystem::path data_;
    std::filesystem::path socket_;
    int databases_ = 0;
};

// The benchmark's SQL in PostgreSQL's dialect: `?` parameters become $1, $2, ..., and DOUBLE
// becomes DOUBLE PRECISION.
std::string ForPostgres(const std::string &sql)
{
    std::string out;
    int parameter = 0;
    bool quoted = false;
    for (std::size_t i = 0; i < sql.size(); ++i)
    {
        const char c = sql[i];
        if (c == '\'')
        {
            quoted = !quoted;
        }
        if (c == '?' && !quoted)
        {
            out += "$" + std::to_string(++parameter);
            continue;
        }
        if (!quoted && sql.compare(i, 6, "DOUBLE") == 0 &&
            (i == 0 || !std::isalnum(static_cast<unsigned char>(sql[i - 1]))) &&
            (i + 6 == sql.size() || !std::isalnum(static_cast<unsigned char>(sql[i + 6]))) &&
            sql.compare(i + 6, 10, " PRECISION") != 0)
        {
            out += "DOUBLE PRECISION";
            i += 5;
            continue;
        }
        out += c;
    }
    return out;
}

class PostgresStatement final : public Statement
{
public:
    PostgresStatement(PGconn *conn, std::string name, int parameters)
        : conn_(conn), name_(std::move(name)), values_(static_cast<std::size_t>(parameters))
    {
    }
    ~PostgresStatement() override
    {
        PQclear(PQexec(conn_, ("DEALLOCATE " + name_).c_str()));
    }

    void Int(int index, std::int64_t value) override { Set(index, std::to_string(value)); }
    void Double(int index, double value) override
    {
        char text[32];
        std::snprintf(text, sizeof(text), "%.17g", value);
        Set(index, text);
    }
    void Text(int index, const std::string &value) override { Set(index, value); }

    std::optional<double> Run() override
    {
        std::vector<const char *> values = Values();
        PGresult *result = PQexecPrepared(conn_, name_.c_str(), static_cast<int>(values.size()),
                                          values.data(), nullptr, nullptr, 0);
        Check(result);
        std::optional<double> first;
        if (PQresultStatus(result) == PGRES_TUPLES_OK && PQntuples(result) > 0 &&
            PQnfields(result) > 0 && PQgetisnull(result, 0, 0) == 0)
        {
            first = std::strtod(PQgetvalue(result, 0, 0), nullptr);
        }
        PQclear(result);
        return first;
    }

    // PostgreSQL's way to send many statements without waiting for each: pipeline mode.
    void Add() override
    {
        if (PQpipelineStatus(conn_) == PQ_PIPELINE_OFF && PQenterPipelineMode(conn_) != 1)
        {
            Fail(std::string("PostgreSQL: ") + PQerrorMessage(conn_));
        }
        std::vector<const char *> values = Values();
        if (PQsendQueryPrepared(conn_, name_.c_str(), static_cast<int>(values.size()),
                                values.data(), nullptr, nullptr, 0) != 1)
        {
            Fail(std::string("PostgreSQL: ") + PQerrorMessage(conn_));
        }
        ++pending_;
    }
    void Flush() override
    {
        if (pending_ == 0)
        {
            return;
        }
        if (PQpipelineSync(conn_) != 1)
        {
            Fail(std::string("PostgreSQL: ") + PQerrorMessage(conn_));
        }
        for (; pending_ > 0; --pending_)
        {
            while (PGresult *result = PQgetResult(conn_))
            {
                Check(result);
                PQclear(result);
            }
        }
        PGresult *sync = PQgetResult(conn_);
        if (PQresultStatus(sync) != PGRES_PIPELINE_SYNC)
        {
            Fail(std::string("PostgreSQL: the pipeline didn't end: ") + PQerrorMessage(conn_));
        }
        PQclear(sync);
        PQexitPipelineMode(conn_);
    }

private:
    void Set(int index, std::string value)
    {
        values_.at(static_cast<std::size_t>(index - 1)) = std::move(value);
    }
    std::vector<const char *> Values() const
    {
        std::vector<const char *> values;
        for (const std::string &value : values_)
        {
            values.push_back(value.c_str());
        }
        return values;
    }
    void Check(PGresult *result) const
    {
        const ExecStatusType status = PQresultStatus(result);
        if (status != PGRES_COMMAND_OK && status != PGRES_TUPLES_OK)
        {
            const std::string error = PQresultErrorMessage(result);
            PQclear(result);
            Fail("PostgreSQL: " + error);
        }
    }

    PGconn *conn_;
    std::string name_;
    std::vector<std::string> values_;
    int pending_ = 0;
};

class Postgres final : public Engine
{
public:
    // `workers` parallel workers per query besides the leader: 0, or one per core but one.
    Postgres(PostgresCluster &cluster, int workers) : cluster_(cluster), workers_(workers)
    {
        database_ = cluster_.CreateDatabase();
        conn_ = PQconnectdb(cluster_.Conninfo(database_).c_str());
        if (PQstatus(conn_) != CONNECTION_OK)
        {
            Fail(std::string("can't connect to PostgreSQL: ") + PQerrorMessage(conn_));
        }
        Exec("SET max_parallel_workers_per_gather = " + std::to_string(workers_));
    }
    ~Postgres() override
    {
        PQfinish(conn_);
        cluster_.DropDatabase(database_);
    }

    std::string Name() const override
    {
        const int version = PQserverVersion(conn_);
        const int cores = workers_ + 1;
        return "PostgreSQL " + std::to_string(version / 10000) + "." +
               std::to_string(version % 10000) + ", " + std::to_string(cores) +
               (cores == 1 ? " core" : " cores");
    }
    std::string Layout() const override { return "postgres"; }
    std::string TableSuffix() const override { return ""; }
    void Exec(const std::string &sql) override
    {
        PGresult *result = PQexec(conn_, ForPostgres(sql).c_str());
        const ExecStatusType status = PQresultStatus(result);
        const std::string error = PQresultErrorMessage(result);
        PQclear(result);
        if (status != PGRES_COMMAND_OK && status != PGRES_TUPLES_OK)
        {
            Fail("PostgreSQL: " + sql + ": " + error);
        }
    }
    std::unique_ptr<Statement> Prepare(const std::string &sql) override
    {
        const std::string text = ForPostgres(sql);
        const std::string name = "s" + std::to_string(++statements_);
        PGresult *result = PQprepare(conn_, name.c_str(), text.c_str(), 0, nullptr);
        const ExecStatusType status = PQresultStatus(result);
        const std::string error = PQresultErrorMessage(result);
        PQclear(result);
        if (status != PGRES_COMMAND_OK)
        {
            Fail("PostgreSQL: " + sql + ": " + error);
        }
        const int parameters =
            static_cast<int>(std::count(sql.begin(), sql.end(), '?')); // none in literals here
        return std::make_unique<PostgresStatement>(conn_, name, parameters);
    }

private:
    PostgresCluster &cluster_;
    int workers_;
    std::string database_;
    PGconn *conn_ = nullptr;
    int statements_ = 0;
};

#endif // MAPSQL_BENCH_POSTGRES

#ifdef MAPSQL_BENCH_DUCKDB

class DuckdbStatement final : public Statement
{
public:
    // `table` is set for `INSERT INTO table VALUES (?, ...)`, whose batches go through DuckDB's
    // appender, its fastest way to add many rows.
    DuckdbStatement(duckdb_connection conn, duckdb_prepared_statement stmt, std::string table)
        : conn_(conn), stmt_(stmt), table_(std::move(table))
    {
    }
    ~DuckdbStatement() override
    {
        if (appender_ != nullptr)
        {
            duckdb_appender_destroy(&appender_);
        }
        duckdb_destroy_prepare(&stmt_);
    }

    void Int(int index, std::int64_t value) override
    {
        duckdb_bind_int64(stmt_, static_cast<idx_t>(index), value);
        Keep(index, Bound{Bound::kInt, value, 0, {}});
    }
    void Double(int index, double value) override
    {
        duckdb_bind_double(stmt_, static_cast<idx_t>(index), value);
        Keep(index, Bound{Bound::kDouble, 0, value, {}});
    }
    void Text(int index, const std::string &value) override
    {
        duckdb_bind_varchar_length(stmt_, static_cast<idx_t>(index), value.data(),
                                   static_cast<idx_t>(value.size()));
        Keep(index, Bound{Bound::kText, 0, 0, value});
    }

    std::optional<double> Run() override
    {
        duckdb_result result;
        if (duckdb_execute_prepared(stmt_, &result) != DuckDBSuccess)
        {
            const std::string error = duckdb_result_error(&result);
            duckdb_destroy_result(&result);
            Fail("DuckDB: " + error);
        }
        std::optional<double> first;
        if (duckdb_column_count(&result) > 0 && duckdb_row_count(&result) > 0 &&
            !duckdb_value_is_null(&result, 0, 0))
        {
            first = duckdb_value_double(&result, 0, 0);
        }
        duckdb_destroy_result(&result);
        return first;
    }

    void Add() override
    {
        if (table_.empty())
        {
            Run();
            return;
        }
        if (appender_ == nullptr &&
            duckdb_appender_create(conn_, nullptr, table_.c_str(), &appender_) != DuckDBSuccess)
        {
            Fail("DuckDB: can't append to " + table_);
        }
        for (const Bound &value : bound_)
        {
            const duckdb_state state =
                value.kind == Bound::kInt ? duckdb_append_int64(appender_, value.integer)
                : value.kind == Bound::kDouble
                    ? duckdb_append_double(appender_, value.real)
                    : duckdb_append_varchar_length(appender_, value.text.data(),
                                                   static_cast<idx_t>(value.text.size()));
            if (state != DuckDBSuccess)
            {
                Fail(std::string("DuckDB: ") + duckdb_appender_error(appender_));
            }
        }
        if (duckdb_appender_end_row(appender_) != DuckDBSuccess)
        {
            Fail(std::string("DuckDB: ") + duckdb_appender_error(appender_));
        }
    }
    void Flush() override
    {
        if (appender_ != nullptr && duckdb_appender_flush(appender_) != DuckDBSuccess)
        {
            Fail(std::string("DuckDB: ") + duckdb_appender_error(appender_));
        }
    }

private:
    struct Bound
    {
        enum Kind
        {
            kInt,
            kDouble,
            kText
        } kind;
        std::int64_t integer;
        double real;
        std::string text;
    };
    void Keep(int index, Bound value)
    {
        if (table_.empty())
        {
            return;
        }
        if (bound_.size() < static_cast<std::size_t>(index))
        {
            bound_.resize(static_cast<std::size_t>(index), Bound{Bound::kInt, 0, 0, {}});
        }
        bound_[static_cast<std::size_t>(index - 1)] = std::move(value);
    }

    duckdb_connection conn_;
    duckdb_prepared_statement stmt_;
    std::string table_;
    duckdb_appender appender_ = nullptr;
    std::vector<Bound> bound_;
};

class Duckdb final : public Engine
{
public:
    // `threads` is 1, or 0 for DuckDB's default (one per core).
    Duckdb(const std::string &path, int threads) : threads_(threads > 0 ? threads : Cores())
    {
        if (duckdb_open(path.c_str(), &db_) != DuckDBSuccess ||
            duckdb_connect(db_, &conn_) != DuckDBSuccess)
        {
            Fail("can't open DuckDB");
        }
        Exec("SET threads = " + std::to_string(threads_));
    }
    ~Duckdb() override
    {
        duckdb_disconnect(&conn_);
        duckdb_close(&db_);
    }

    std::string Name() const override
    {
        std::string version = duckdb_library_version();
        if (!version.empty() && version[0] == 'v')
        {
            version.erase(0, 1);
        }
        return "DuckDB " + version + ", " + std::to_string(threads_) +
               (threads_ == 1 ? " core" : " cores");
    }
    std::string Layout() const override { return "duckdb"; }
    std::string TableSuffix() const override { return ""; }
    void Exec(const std::string &sql) override
    {
        duckdb_result result;
        if (duckdb_query(conn_, sql.c_str(), &result) != DuckDBSuccess)
        {
            const std::string error = duckdb_result_error(&result);
            duckdb_destroy_result(&result);
            Fail("DuckDB: " + sql + ": " + error);
        }
        duckdb_destroy_result(&result);
    }
    std::unique_ptr<Statement> Prepare(const std::string &sql) override
    {
        duckdb_prepared_statement stmt = nullptr;
        if (duckdb_prepare(conn_, sql.c_str(), &stmt) != DuckDBSuccess)
        {
            const std::string error = duckdb_prepare_error(stmt);
            duckdb_destroy_prepare(&stmt);
            Fail("DuckDB: " + sql + ": " + error);
        }
        // INSERT INTO name VALUES (?, ...): batches use the appender.
        std::string table;
        const std::string prefix = "INSERT INTO ";
        if (sql.starts_with(prefix))
        {
            const std::size_t end = sql.find(' ', prefix.size());
            if (end != std::string::npos && sql.compare(end, 8, " VALUES ") == 0)
            {
                table = sql.substr(prefix.size(), end - prefix.size());
            }
        }
        return std::make_unique<DuckdbStatement>(conn_, stmt, table);
    }

private:
    int threads_;
    duckdb_database db_ = nullptr;
    duckdb_connection conn_ = nullptr;
};

#endif // MAPSQL_BENCH_DUCKDB

// ----- Workloads ----------------------------------------------------------------------------

const std::vector<std::string> kCategories = {"books",  "games",  "garden", "kitchen", "music",
                                              "office", "sports", "tools",  "toys",    "travel"};
const std::vector<std::string> kRegions = {"north", "south", "east", "west"};

struct Measurement
{
    std::string workload;
    std::string unit; // what `rate` counts per second
    double seconds = 0;
    double operations = 0;
    double Rate() const { return seconds > 0 ? operations / seconds : 0; }
};

// Runs `step` `count` times (or until `budget` seconds pass, after at least one), timing it.
Measurement Time(const std::string &workload, const std::string &unit, std::int64_t count,
                 double budget, const std::function<void(std::int64_t)> &step)
{
    const Clock::time_point start = Clock::now();
    std::int64_t done = 0;
    for (; done < count; ++done)
    {
        step(done);
        if (done % 16 == 0 && done > 0 &&
            std::chrono::duration<double>(Clock::now() - start).count() > budget)
        {
            ++done;
            break;
        }
    }
    const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
    return {workload, unit, seconds, static_cast<double>(done)};
}

struct Results
{
    std::vector<Measurement> measurements;
    std::map<std::string, double> answers; // the checksums the engines must agree on
};

Results RunWorkloads(Engine &engine, std::int64_t rows, double budget, std::uint64_t seed)
{
    Results results;
    std::mt19937_64 rng(seed);
    const auto pick = [&](std::int64_t n)
    {
        return static_cast<std::int64_t>(
            std::uniform_int_distribution<std::int64_t>(0, n - 1)(rng));
    };
    const std::string suffix = engine.TableSuffix();
    engine.Exec("CREATE TABLE sales (id BIGINT PRIMARY KEY, customer BIGINT, product BIGINT,"
                " category TEXT, region TEXT, quantity BIGINT, price DOUBLE, amount DOUBLE,"
                " day BIGINT, note TEXT)" +
                suffix);
    engine.Exec("CREATE TABLE log (id BIGINT, message TEXT)" + suffix);

    // 1. Load the rows in one transaction.
    {
        std::unique_ptr<Statement> insert =
            engine.Prepare("INSERT INTO sales VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
        engine.Exec("BEGIN");
        results.measurements.push_back(
            Time("bulk load (one transaction)", "rows/s", rows, 1e9,
                 [&](std::int64_t i)
                 {
                     const std::int64_t quantity = 1 + pick(10);
                     const double price = 1.0 + static_cast<double>(pick(10000)) / 100.0;
                     insert->Int(1, i);
                     insert->Int(2, pick(rows / 10 + 1));
                     insert->Int(3, pick(1000));
                     insert->Text(4, kCategories[static_cast<std::size_t>(pick(10))]);
                     insert->Text(5, kRegions[static_cast<std::size_t>(pick(4))]);
                     insert->Int(6, quantity);
                     insert->Double(7, price);
                     insert->Double(8, price * static_cast<double>(quantity));
                     insert->Int(9, i / 100); // in time order, as logs and sales arrive
                     insert->Text(10, "order note " + std::to_string(i) + " with some words in it");
                     insert->Run();
                 }));
        const Clock::time_point start = Clock::now();
        engine.Exec("COMMIT");
        Measurement &load = results.measurements.back();
        load.seconds += std::chrono::duration<double>(Clock::now() - start).count();
    }

    // 1b. The same rows again, into a copy of the table, each engine its fastest way: MapSQL in
    // batches of 1,000 (mapsql_run_batch), SQLite (which has no batches) a statement per row.
    {
        engine.Exec("CREATE TABLE sales_copy (id BIGINT PRIMARY KEY, customer BIGINT, product"
                    " BIGINT, category TEXT, region TEXT, quantity BIGINT, price DOUBLE, amount"
                    " DOUBLE, day BIGINT, note TEXT)" +
                    suffix);
        std::unique_ptr<Statement> insert =
            engine.Prepare("INSERT INTO sales_copy VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
        std::mt19937_64 same(seed);
        const auto pick_same = [&](std::int64_t n)
        {
            return static_cast<std::int64_t>(
                std::uniform_int_distribution<std::int64_t>(0, n - 1)(same));
        };
        const Clock::time_point start = Clock::now();
        engine.Exec("BEGIN");
        for (std::int64_t i = 0; i < rows; ++i)
        {
            const std::int64_t quantity = 1 + pick_same(10);
            const double price = 1.0 + static_cast<double>(pick_same(10000)) / 100.0;
            insert->Int(1, i);
            insert->Int(2, pick_same(rows / 10 + 1));
            insert->Int(3, pick_same(1000));
            insert->Text(4, kCategories[static_cast<std::size_t>(pick_same(10))]);
            insert->Text(5, kRegions[static_cast<std::size_t>(pick_same(4))]);
            insert->Int(6, quantity);
            insert->Double(7, price);
            insert->Double(8, price * static_cast<double>(quantity));
            insert->Int(9, i / 100);
            insert->Text(10, "order note " + std::to_string(i) + " with some words in it");
            insert->Add();
            if ((i + 1) % 1000 == 0)
            {
                insert->Flush();
            }
        }
        insert->Flush();
        engine.Exec("COMMIT");
        const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
        results.measurements.push_back({"bulk load, batches of 1,000 (MapSQL's batch call)",
                                        "rows/s", seconds, static_cast<double>(rows)});
        insert.reset();
        engine.Exec("DROP TABLE sales_copy");
    }

    // 2. Writes that commit one by one, then the same number in one transaction.
    {
        std::unique_ptr<Statement> insert = engine.Prepare("INSERT INTO log VALUES (?, ?)");
        const auto write = [&](std::int64_t i)
        {
            insert->Int(1, i);
            insert->Text(2, "event " + std::to_string(i));
            insert->Run();
        };
        results.measurements.push_back(Time("insert, a commit each", "commits/s", 300, 1e9, write));
        engine.Exec("BEGIN");
        Measurement batched = Time("insert, one commit for all", "rows/s", 300, 1e9, write);
        const Clock::time_point start = Clock::now();
        engine.Exec("COMMIT");
        batched.seconds += std::chrono::duration<double>(Clock::now() - start).count();
        results.measurements.push_back(batched);
    }

    // 3. Point lookups by primary key.
    {
        std::unique_ptr<Statement> lookup = engine.Prepare("SELECT amount FROM sales WHERE id = ?");
        double sum = 0;
        results.measurements.push_back(Time("lookup by primary key", "queries/s", 20000, budget,
                                            [&](std::int64_t)
                                            {
                                                lookup->Int(1, pick(rows));
                                                sum += lookup->Run().value_or(0);
                                            }));
    }

    // 4. A lookup on a column without an index, then with one.
    {
        std::unique_ptr<Statement> lookup =
            engine.Prepare("SELECT count(*) FROM sales WHERE customer = ?");
        double first = 0;
        results.measurements.push_back(Time("lookup, no index (scan)", "queries/s", 2000, budget,
                                            [&](std::int64_t i)
                                            {
                                                lookup->Int(1, i % (rows / 10 + 1));
                                                first += lookup->Run().value_or(0);
                                            }));
        engine.Exec("CREATE INDEX sales_customer ON sales (customer)");
        std::unique_ptr<Statement> indexed =
            engine.Prepare("SELECT count(*) FROM sales WHERE customer = ?");
        double second = 0;
        Measurement with = Time("lookup, with an index", "queries/s", 20000, budget,
                                [&](std::int64_t i)
                                {
                                    indexed->Int(1, i % (rows / 10 + 1));
                                    second += indexed->Run().value_or(0);
                                });
        results.measurements.push_back(with);
        // The same customers counted the same way, scan or index.
        std::unique_ptr<Statement> check =
            engine.Prepare("SELECT count(*) FROM sales WHERE customer < 50");
        results.answers["customers below 50"] = check->Run().value_or(-1);
    }

    // 5. Ranges of the primary key.
    {
        std::unique_ptr<Statement> range =
            engine.Prepare("SELECT sum(quantity) FROM sales WHERE id BETWEEN ? AND ?");
        results.measurements.push_back(Time("range of 100 keys", "queries/s", 5000, budget,
                                            [&](std::int64_t)
                                            {
                                                const std::int64_t from = pick(rows);
                                                range->Int(1, from);
                                                range->Int(2, from + 99);
                                                range->Run();
                                            }));
    }

    // 6. Updates by key, in one transaction.
    {
        std::unique_ptr<Statement> update =
            engine.Prepare("UPDATE sales SET quantity = quantity + 1 WHERE id = ?");
        engine.Exec("BEGIN");
        // A fixed number, since later answers depend on them.
        Measurement updates = Time("update by key", "rows/s", 5000, 1e9,
                                   [&](std::int64_t i)
                                   {
                                       update->Int(1, (i * 7919) % rows);
                                       update->Run();
                                   });
        const Clock::time_point start = Clock::now();
        engine.Exec("COMMIT");
        updates.seconds += std::chrono::duration<double>(Clock::now() - start).count();
        results.measurements.push_back(updates);
    }

    // 7. Analytics: aggregates over the whole table.
    {
        std::unique_ptr<Statement> group =
            engine.Prepare("SELECT sum(amount), count(*), avg(price) FROM sales GROUP BY category "
                           "ORDER BY category");
        std::unique_ptr<Statement> filtered =
            engine.Prepare("SELECT sum(amount) FROM sales WHERE region = 'north' AND quantity > 5");
        std::unique_ptr<Statement> total = engine.Prepare("SELECT sum(amount) FROM sales");
        results.measurements.push_back(
            Time("aggregate by group", "rows scanned/s", 20, budget, [&](std::int64_t)
                 { results.answers["books amount"] = group->Run().value_or(0); }));
        results.measurements.back().operations *= static_cast<double>(rows);
        results.measurements.push_back(
            Time("filtered aggregate", "rows scanned/s", 20, budget, [&](std::int64_t)
                 { results.answers["north amount"] = filtered->Run().value_or(0); }));
        results.measurements.back().operations *= static_cast<double>(rows);
        results.answers["total amount"] = total->Run().value_or(0);
    }

    // 8. A time window, with no index, then with a zone map (MapSQL) or a B-tree (SQLite).
    {
        const std::int64_t days = rows / 100;
        const auto window = [&](Statement &statement)
        {
            const std::int64_t from = pick(std::max<std::int64_t>(1, days - 10));
            statement.Int(1, from);
            statement.Int(2, from + 9);
            statement.Run();
        };
        std::unique_ptr<Statement> scan =
            engine.Prepare("SELECT sum(amount) FROM sales WHERE day BETWEEN ? AND ?");
        results.measurements.push_back(Time("time window, no index", "queries/s", 200, budget,
                                            [&](std::int64_t) { window(*scan); }));
        engine.Exec(engine.Name().starts_with("MapSQL")
                        ? "CREATE INDEX sales_day ON sales USING zonemap (day)"
                        : "CREATE INDEX sales_day ON sales (day)");
        std::unique_ptr<Statement> indexed =
            engine.Prepare("SELECT sum(amount) FROM sales WHERE day BETWEEN ? AND ?");
        results.measurements.push_back(Time("time window, zone map or index", "queries/s", 2000,
                                            budget, [&](std::int64_t) { window(*indexed); }));
    }

    // 9. Deleting a tenth of the rows.
    {
        const Clock::time_point start = Clock::now();
        engine.Exec("DELETE FROM sales WHERE id % 10 = 0");
        const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
        results.measurements.push_back(
            {"delete a tenth", "rows/s", seconds, static_cast<double>(rows / 10)});
        std::unique_ptr<Statement> left = engine.Prepare("SELECT count(*) FROM sales");
        results.answers["rows left"] = left->Run().value_or(-1);
    }
    return results;
}

// ----- The wide suite -------------------------------------------------------------------------

constexpr int kDetailColumns = 40;
const std::vector<std::string> kStatuses = {"new", "paid", "shipped", "returned"};
const std::vector<std::string> kHotColumns = {"id",       "customer", "status", "items",
                                              "priority", "region",   "total",  "placed"};

std::string DetailName(int i)
{
    return "d" + std::to_string(i + 1);
}

// What the CREATE TABLE ends with for this engine: the hybrid layout keeps the hot columns in
// one row-format group and the details in another.
std::string WideSuffix(const Engine &engine)
{
    if (engine.Layout() == "column")
    {
        return " USING COLUMN";
    }
    if (engine.Layout() != "hybrid")
    {
        return "";
    }
    std::string hot;
    for (const std::string &column : kHotColumns)
    {
        hot += (hot.empty() ? "\"" : ", \"") + column + "\"";
    }
    std::string details;
    for (int i = 0; i < kDetailColumns; ++i)
    {
        details += (i == 0 ? "\"" : ", \"") + DetailName(i) + "\"";
    }
    return " WITH LAYOUT '{\"layout\": \"hybrid\", \"groups\": [{\"columns\": [" + hot +
           "]}, {\"columns\": [" + details + "]}]}'";
}

Results RunWideWorkloads(Engine &engine, std::int64_t rows, double budget, std::uint64_t seed)
{
    Results results;
    std::mt19937_64 rng(seed);
    const auto pick = [&](std::int64_t n)
    {
        return static_cast<std::int64_t>(
            std::uniform_int_distribution<std::int64_t>(0, n - 1)(rng));
    };
    std::string columns = "id BIGINT PRIMARY KEY, customer BIGINT, status TEXT, items BIGINT,"
                          " priority BIGINT, region TEXT, total DOUBLE, placed BIGINT";
    std::string marks = "?, ?, ?, ?, ?, ?, ?, ?";
    for (int i = 0; i < kDetailColumns; ++i)
    {
        columns += ", " + DetailName(i) + " TEXT";
        marks += ", ?";
    }
    engine.Exec("CREATE TABLE orders (" + columns + ")" + WideSuffix(engine));

    // 1. Load the orders in one transaction: about a kilobyte each.
    {
        std::unique_ptr<Statement> insert =
            engine.Prepare("INSERT INTO orders VALUES (" + marks + ")");
        engine.Exec("BEGIN");
        results.measurements.push_back(
            Time("bulk load (one transaction)", "rows/s", rows, 1e9,
                 [&](std::int64_t i)
                 {
                     insert->Int(1, i);
                     insert->Int(2, pick(rows / 10 + 1));
                     insert->Text(3, kStatuses[static_cast<std::size_t>(pick(4))]);
                     insert->Int(4, 1 + pick(9));
                     insert->Int(5, pick(3));
                     insert->Text(6, kRegions[static_cast<std::size_t>(pick(4))]);
                     insert->Double(7, 1.0 + static_cast<double>(pick(100000)) / 100.0);
                     insert->Int(8, i / 100);
                     for (int d = 0; d < kDetailColumns; ++d)
                     {
                         insert->Text(9 + d, "detail " + std::to_string(d) + " of order " +
                                                 std::to_string(i));
                     }
                     insert->Run();
                 }));
        const Clock::time_point start = Clock::now();
        engine.Exec("COMMIT");
        results.measurements.back().seconds +=
            std::chrono::duration<double>(Clock::now() - start).count();
    }

    // 2. What an order page shows: the hot columns of one order, by key.
    {
        std::unique_ptr<Statement> fetch =
            engine.Prepare("SELECT total, customer, status, items, priority, region, placed"
                           " FROM orders WHERE id = ?");
        double sum = 0;
        results.measurements.push_back(Time("fetch an order's hot columns", "queries/s", rows,
                                            budget,
                                            [&](std::int64_t)
                                            {
                                                fetch->Int(1, pick(rows));
                                                sum += fetch->Run().value_or(0);
                                            }));
    }

    // 3. Changing an order's status, by key: with random numbers of its own, so that every engine
    // changes the same orders however many fetches the time budget allowed before.
    {
        std::mt19937_64 keys(seed ^ 0x9e3779b97f4a7c15);
        const auto pick_key = [&](std::int64_t n)
        {
            return static_cast<std::int64_t>(
                std::uniform_int_distribution<std::int64_t>(0, n - 1)(keys));
        };
        std::unique_ptr<Statement> update =
            engine.Prepare("UPDATE orders SET status = ?, items = items + 1 WHERE id = ?");
        engine.Exec("BEGIN");
        // A fixed number, so every engine ends with the same orders.
        Measurement changed =
            Time("update an order's status", "rows/s", 5000, 1e9,
                 [&](std::int64_t)
                 {
                     update->Text(1, kStatuses[static_cast<std::size_t>(pick_key(4))]);
                     update->Int(2, pick_key(rows));
                     update->Run();
                 });
        const Clock::time_point start = Clock::now();
        engine.Exec("COMMIT");
        changed.seconds += std::chrono::duration<double>(Clock::now() - start).count();
        results.measurements.push_back(changed);
    }

    // 4. A whole order, every column, by key.
    {
        std::unique_ptr<Statement> fetch = engine.Prepare("SELECT * FROM orders WHERE id = ?");
        results.measurements.push_back(Time("fetch a whole order", "queries/s", rows, budget,
                                            [&](std::int64_t)
                                            {
                                                fetch->Int(1, pick(rows));
                                                fetch->Run();
                                            }));
    }

    // 5. The analytics: two hot columns of every order.
    {
        std::unique_ptr<Statement> by_region =
            engine.Prepare("SELECT sum(total), region FROM orders GROUP BY region ORDER BY region");
        Measurement scan = Time("revenue by region", "rows scanned/s", 20, budget,
                                [&](std::int64_t) { by_region->Run(); });
        scan.operations *= static_cast<double>(rows);
        results.measurements.push_back(scan);
        results.answers["revenue of the first region"] = by_region->Run().value_or(-1);
        std::unique_ptr<Statement> shipped =
            engine.Prepare("SELECT sum(total) FROM orders WHERE status = 'shipped'");
        Measurement filtered = Time("revenue of shipped orders", "rows scanned/s", 20, budget,
                                    [&](std::int64_t) { shipped->Run(); });
        filtered.operations *= static_cast<double>(rows);
        results.measurements.push_back(filtered);
        results.answers["shipped revenue"] = std::round(shipped->Run().value_or(-1));
    }
    return results;
}

// ----- The timeseries suite -------------------------------------------------------------------

Results RunTimeseriesWorkloads(Engine &engine, std::int64_t rows, double budget, std::uint64_t seed)
{
    Results results;
    std::mt19937_64 rng(seed);
    const auto pick = [&](std::int64_t n)
    {
        return static_cast<std::int64_t>(
            std::uniform_int_distribution<std::int64_t>(0, n - 1)(rng));
    };
    const bool mapsql = engine.Name().starts_with("MapSQL");
    engine.Exec("CREATE TABLE events (ts BIGINT NOT NULL, sensor BIGINT NOT NULL, value DOUBLE,"
                " kwh DECIMAL(12, 3), status TEXT)" +
                std::string(engine.Layout() == "column" ? " USING COLUMN" : ""));
    engine.Exec(mapsql ? "CREATE INDEX events_ts ON events USING zonemap (ts)"
                       : "CREATE INDEX events_ts ON events (ts)");

    // 1. Ingest in time order, a transaction per 1,000 events: one a second for `rows` seconds.
    {
        std::unique_ptr<Statement> insert =
            engine.Prepare("INSERT INTO events VALUES (?, ?, ?, ?, ?)");
        const Clock::time_point start = Clock::now();
        for (std::int64_t i = 0; i < rows; ++i)
        {
            if (i % 1000 == 0)
            {
                engine.Exec(i == 0 ? "BEGIN" : "COMMIT; BEGIN");
            }
            insert->Int(1, i);
            insert->Int(2, pick(100));
            insert->Double(3, static_cast<double>(pick(100000)) / 100.0);
            insert->Double(4, static_cast<double>(pick(5000)) / 1000.0);
            insert->Text(5, pick(50) == 0 ? "alarm" : "ok");
            insert->Run();
        }
        engine.Exec("COMMIT");
        const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
        results.measurements.push_back(
            {"ingest, 1,000 events a commit", "rows/s", seconds, static_cast<double>(rows)});
    }

    // 1b. The same ingest into a copy, each engine its fastest way: MapSQL a batch per commit,
    // SQLite (which has no batches) a statement per row.
    {
        engine.Exec("CREATE TABLE events_copy (ts BIGINT NOT NULL, sensor BIGINT NOT NULL, value"
                    " DOUBLE, kwh DECIMAL(12, 3), status TEXT)" +
                    std::string(engine.Layout() == "column" ? " USING COLUMN" : ""));
        std::unique_ptr<Statement> insert =
            engine.Prepare("INSERT INTO events_copy VALUES (?, ?, ?, ?, ?)");
        const Clock::time_point start = Clock::now();
        for (std::int64_t i = 0; i < rows; ++i)
        {
            if (i % 1000 == 0)
            {
                if (i > 0)
                {
                    insert->Flush();
                }
                engine.Exec(i == 0 ? "BEGIN" : "COMMIT; BEGIN");
            }
            insert->Int(1, i);
            insert->Int(2, i % 100);
            insert->Double(3, static_cast<double>(i % 100000) / 100.0);
            insert->Double(4, static_cast<double>(i % 5000) / 1000.0);
            insert->Text(5, i % 50 == 0 ? "alarm" : "ok");
            insert->Add();
        }
        insert->Flush();
        engine.Exec("COMMIT");
        const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
        results.measurements.push_back({"ingest, a batch of 1,000 a commit (MapSQL's batch call)",
                                        "rows/s", seconds, static_cast<double>(rows)});
        insert.reset();
        engine.Exec("DROP TABLE events_copy");
    }

    // 2. Windows of time: the last 1%, and a quarter of everything.
    const auto window =
        [&](const std::string &name, const std::string &sql, std::int64_t width, std::int64_t count)
    {
        std::unique_ptr<Statement> query = engine.Prepare(sql);
        results.measurements.push_back(Time(name, "queries/s", count, budget,
                                            [&](std::int64_t)
                                            {
                                                const std::int64_t from = pick(rows - width + 1);
                                                query->Int(1, from);
                                                query->Int(2, from + width - 1);
                                                query->Run();
                                            }));
        query->Int(1, rows / 2);
        query->Int(2, rows / 2 + width - 1);
        results.answers[name] = std::round(query->Run().value_or(-1) * 100);
    };
    window("average of the last 1%", "SELECT avg(value) FROM events WHERE ts BETWEEN ? AND ?",
           rows / 100, 2000);
    window("average and alarms of a quarter",
           "SELECT avg(value), count(*) FROM events WHERE ts BETWEEN ? AND ?", rows / 4, 200);
    window("a quarter's events, peak and energy",
           "SELECT count(*), max(value), sum(kwh) FROM events WHERE ts BETWEEN ? AND ?", rows / 4,
           2000);
    window("a quarter's report by sensor",
           "SELECT sum(value), sensor FROM events WHERE ts BETWEEN ? AND ? GROUP BY sensor"
           " ORDER BY sensor",
           rows / 4, 100);

    // 3. Retention: drop the oldest tenth.
    {
        const Clock::time_point start = Clock::now();
        engine.Exec("DELETE FROM events WHERE ts < " + std::to_string(rows / 10));
        const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
        results.measurements.push_back({"retention: delete the oldest tenth", "rows/s", seconds,
                                        static_cast<double>(rows / 10)});
        std::unique_ptr<Statement> left = engine.Prepare("SELECT count(*) FROM events");
        results.answers["events left"] = left->Run().value_or(-1);
    }
    return results;
}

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
        std::snprintf(text, sizeof(text), "%.1f", rate);
    }
    return text;
}

std::string Escape(const std::string &text)
{
    std::string out;
    for (const char c : text)
    {
        out += c == '"' ? "\\\"" : std::string(1, c);
    }
    return out;
}

} // namespace

int main(int argc, char **argv)
{
    std::vector<std::int64_t> scales = {10000, 100000, 1000000};
    // On a real disk: a temporary directory is often in memory (tmpfs), where syncing is free and
    // the commit numbers would mean nothing.
    std::filesystem::path dir = std::filesystem::current_path() / "mapsql_bench_data";
    std::string json_path;
    double budget = 3.0;
    std::vector<std::string> engines;
    std::string suite = "main";
    for (int i = 1; i + 1 < argc; i += 2)
    {
        const std::string option = argv[i];
        const std::string value = argv[i + 1];
        if (option == "--scales")
        {
            scales.clear();
            std::stringstream list(value);
            for (std::string item; std::getline(list, item, ',');)
            {
                scales.push_back(std::stoll(item));
            }
        }
        else if (option == "--dir")
        {
            dir = value;
        }
        else if (option == "--json")
        {
            json_path = value;
        }
        else if (option == "--seconds")
        {
            budget = std::stod(value);
        }
        else if (option == "--suite")
        {
            suite = value;
            if (suite != "main" && suite != "wide" && suite != "timeseries")
            {
                Fail("the suites are main, wide and timeseries, not " + suite);
            }
        }
        else if (option == "--engines")
        {
            engines.clear();
            std::stringstream list(value);
            for (std::string item; std::getline(list, item, ',');)
            {
                engines.push_back(item);
            }
        }
        else
        {
            Fail("unknown option " + option);
        }
    }
    if (engines.empty())
    {
        engines = suite == "wide"
                      ? std::vector<std::string>{"row", "column", "hybrid", "sqlite", "sqlite-rowid"}
                  : suite == "timeseries"
                      ? std::vector<std::string>{"row", "column", "sqlite"}
                      : std::vector<std::string>{"row", "column", "pax", "sqlite", "sqlite-rowid"};
#ifdef MAPSQL_BENCH_DUCKDB
        engines.insert(engines.end(), {"duckdb-1", "duckdb"});
#endif
#ifdef MAPSQL_BENCH_POSTGRES
        engines.insert(engines.end(), {"postgres-1", "postgres"});
#endif
    }
    std::filesystem::create_directories(dir);
    std::ofstream json;
    if (!json_path.empty())
    {
        json.open(json_path);
        json << "[\n";
    }
    bool first_json = true;
    bool agreed = true;
    for (const std::int64_t rows : scales)
    {
        std::printf("\n### %lld rows\n\n", static_cast<long long>(rows));
        std::vector<std::pair<std::string, Results>> runs;
        for (const std::string &engine_name : engines)
        {
            const std::filesystem::path path = dir / ("bench_" + engine_name + ".db");
            for (const char *suffix : {"", "-wal", "-shm", "-journal", ".wal"})
            {
                std::filesystem::remove(path.string() + suffix);
            }
            std::unique_ptr<Engine> engine;
            if (engine_name == "sqlite" || engine_name == "sqlite-rowid")
            {
                engine = std::make_unique<Sqlite>(path.string(), engine_name == "sqlite-rowid");
            }
            else if (engine_name == "duckdb" || engine_name == "duckdb-1")
            {
#ifdef MAPSQL_BENCH_DUCKDB
                engine = std::make_unique<Duckdb>(path.string(), engine_name == "duckdb" ? 0 : 1);
#else
                Fail("this build has no DuckDB: configure with -DMAPSQL_BENCH_RIVALS=ON");
#endif
            }
            else if (engine_name == "postgres" || engine_name == "postgres-1")
            {
#ifdef MAPSQL_BENCH_POSTGRES
                engine = std::make_unique<Postgres>(PostgresCluster::Get(dir),
                                                    engine_name == "postgres" ? Cores() - 1 : 0);
#else
                Fail("this build has no PostgreSQL: configure with -DMAPSQL_BENCH_RIVALS=ON");
#endif
            }
            else
            {
                engine = std::make_unique<Mapsql>(path.string(), engine_name);
            }
            std::fprintf(stderr, "%s, %lld rows...\n", engine->Name().c_str(),
                         static_cast<long long>(rows));
            Results results = suite == "wide" ? RunWideWorkloads(*engine, rows, budget, 20261226)
                              : suite == "timeseries"
                                  ? RunTimeseriesWorkloads(*engine, rows, budget, 20261226)
                                  : RunWorkloads(*engine, rows, budget, 20261226);
            runs.emplace_back(engine->Name(), std::move(results));
            engine.reset();
            for (const char *suffix : {"", "-wal", "-shm", "-journal", ".wal"})
            {
                std::filesystem::remove(path.string() + suffix);
            }
        }
        // The table: one row per workload, one column per engine.
        std::printf("| Workload |");
        for (const auto &[name, results] : runs)
        {
            std::printf(" %s |", name.c_str());
        }
        std::printf("\n|---|");
        for (std::size_t i = 0; i < runs.size(); ++i)
        {
            std::printf("---:|");
        }
        std::printf("\n");
        for (std::size_t w = 0; w < runs[0].second.measurements.size(); ++w)
        {
            const Measurement &first = runs[0].second.measurements[w];
            std::printf("| %s (%s) |", first.workload.c_str(), first.unit.c_str());
            for (const auto &[name, results] : runs)
            {
                std::printf(" %s |", Format(results.measurements[w].Rate()).c_str());
                if (json.is_open())
                {
                    const Measurement &m = results.measurements[w];
                    json << (first_json ? "" : ",\n") << "  {\"rows\": " << rows
                         << ", \"engine\": \"" << Escape(name) << "\", \"workload\": \""
                         << Escape(m.workload) << "\", \"unit\": \"" << Escape(m.unit)
                         << "\", \"seconds\": " << m.seconds << ", \"operations\": " << m.operations
                         << ", \"rate\": " << m.Rate() << "}";
                    first_json = false;
                }
            }
            std::printf("\n");
        }
        // The answers must match across engines: SQLite's are the reference when it ran.
        const auto reference =
            std::find_if(runs.begin(), runs.end(),
                         [](const auto &run) { return run.first.starts_with("SQLite"); });
        const std::string reference_name =
            reference != runs.end() ? reference->first : runs.back().first;
        for (const auto &[question, expected] :
             (reference != runs.end() ? *reference : runs.back()).second.answers)
        {
            for (const auto &[name, results] : runs)
            {
                const double got = results.answers.at(question);
                if (std::fabs(got - expected) > 1e-6 * std::max(1.0, std::fabs(expected)))
                {
                    std::printf("\n**Disagreement**: %s gives %.6f for %s, %s %.6f\n",
                                name.c_str(), got, question.c_str(), reference_name.c_str(),
                                expected);
                    agreed = false;
                }
            }
        }
        std::printf("\nEvery engine gave the same answers: %s\n", agreed ? "yes" : "NO");
        std::fflush(stdout);
    }
    if (json.is_open())
    {
        json << "\n]\n";
    }
    return agreed ? 0 : 2;
}
