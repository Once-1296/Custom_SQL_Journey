// The profiling driver (tools/perf): loads the master benchmark's sales table once, then runs one
// workload in a loop, so a profiler sees nothing else.
//
//     mapsql_profile --workload pk [--engine mapsql|sqlite] [--layout row|column|pax]
//                    [--rows 1000000] [--iterations N] [--warmup N] [--dir DIR] [--fresh]
//                    [--same-process] [--threads N]
//
// The table is kept in DIR between runs (DIR/profile-<engine>-<layout>.db) and loaded only when it
// is missing, or with --fresh. After a load the database is closed and opened again, as a new
// process would find it, unless --same-process asks to query it as the loading process left it.
// The load workloads (load, batchload, insert1) always start from an empty file of their own.
//
// Around the measured loop it writes "enable" and "disable" to the FIFO named by PERF_CTL_FIFO
// (waiting for an answer on PERF_ACK_FIFO), which is what `perf record|stat --control` reads, so
// a profile covers the loop only. It prints the loop's rate on stdout and its user and kernel time
// (getrusage) on stderr. With --warmup 0 and the same arguments every run executes the same
// instructions, which is what tools/perf/instructions.py counts under Cachegrind.

#include "mapsql.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <random>
#include <sqlite3.h>
#include <string>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace
{

[[noreturn]] void Fail(const std::string &what)
{
    std::fprintf(stderr, "mapsql_profile: %s\n", what.c_str());
    std::exit(1);
}

// The same columns and values as mapsql_bench's main suite.
const char *const kCategories[] = {"books",  "games",  "garden", "kitchen", "music",
                                   "office", "sports", "tools",  "toys",    "travel"};
const char *const kRegions[] = {"north", "south", "east", "west"};
constexpr const char *kSalesTable =
    "CREATE TABLE sales (id BIGINT PRIMARY KEY, customer BIGINT, product BIGINT, category TEXT,"
    " region TEXT, quantity BIGINT, price DOUBLE, amount DOUBLE, day BIGINT, note TEXT)";

class Engine
{
public:
    virtual ~Engine() = default;
    virtual void Exec(const std::string &sql) = 0;
    virtual void Prepare(const std::string &sql) = 0; // replaces the current statement
    virtual void Int(int index, std::int64_t value) = 0;
    virtual void Double(int index, double value) = 0;
    virtual void Text(int index, const std::string &value) = 0;
    virtual double Run() = 0; // the first column of the first row, or 0
    virtual void Add() = 0;   // MapSQL: add to the batch; SQLite: run now
    virtual void Flush() = 0;
};

class Mapsql final : public Engine
{
public:
    Mapsql(const std::string &path, int threads)
    {
        const std::string uri =
            "file:" + path + (threads > 0 ? "?threads=" + std::to_string(threads) : "");
        if (mapsql_open(uri.c_str(), nullptr, &db_) != MAPSQL_OK)
        {
            Fail(std::string("can't open MapSQL: ") + mapsql_errmsg(db_));
        }
    }
    ~Mapsql() override
    {
        mapsql_finalize(stmt_);
        mapsql_close(db_);
    }
    void Exec(const std::string &sql) override
    {
        if (mapsql_exec(db_, sql.c_str()) != MAPSQL_OK)
        {
            Fail(sql + ": " + mapsql_errmsg(db_));
        }
    }
    void Prepare(const std::string &sql) override
    {
        mapsql_finalize(stmt_);
        stmt_ = nullptr;
        if (mapsql_prepare(db_, sql.c_str(), &stmt_) != MAPSQL_OK)
        {
            Fail(sql + ": " + mapsql_errmsg(db_));
        }
    }
    void Int(int index, std::int64_t value) override { mapsql_bind_int64(stmt_, index, value); }
    void Double(int index, double value) override { mapsql_bind_double(stmt_, index, value); }
    void Text(int index, const std::string &value) override
    {
        mapsql_bind_text(stmt_, index, value.data(), static_cast<int>(value.size()));
    }
    double Run() override
    {
        double first = 0;
        bool seen = false;
        int code = 0;
        while ((code = mapsql_step(stmt_)) == MAPSQL_ROW)
        {
            if (!seen && mapsql_column_count(stmt_) > 0 && !mapsql_column_is_null(stmt_, 0))
            {
                first = mapsql_column_double(stmt_, 0);
            }
            seen = true;
        }
        if (code != MAPSQL_DONE)
        {
            Fail(mapsql_errmsg(db_));
        }
        mapsql_reset(stmt_);
        return first;
    }
    void Add() override { mapsql_add_batch(stmt_); }
    void Flush() override
    {
        if (mapsql_run_batch(stmt_) != MAPSQL_DONE)
        {
            Fail(mapsql_errmsg(db_));
        }
        mapsql_reset(stmt_);
    }

private:
    mapsql_db *db_ = nullptr;
    mapsql_stmt *stmt_ = nullptr;
};

class Sqlite final : public Engine
{
public:
    explicit Sqlite(const std::string &path)
    {
        if (sqlite3_open(path.c_str(), &db_) != SQLITE_OK)
        {
            Fail("can't open SQLite");
        }
        // As in mapsql_bench, and the same cache as MapSQL's default (64 MiB).
        Exec("PRAGMA journal_mode = WAL; PRAGMA synchronous = FULL; PRAGMA cache_size = -65536");
    }
    ~Sqlite() override
    {
        sqlite3_finalize(stmt_);
        sqlite3_close(db_);
    }
    void Exec(const std::string &sql) override
    {
        char *error = nullptr;
        if (sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, &error) != SQLITE_OK)
        {
            Fail(sql + ": " + (error != nullptr ? error : "?"));
        }
    }
    void Prepare(const std::string &sql) override
    {
        sqlite3_finalize(stmt_);
        stmt_ = nullptr;
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt_, nullptr) != SQLITE_OK)
        {
            Fail(sql + ": " + sqlite3_errmsg(db_));
        }
    }
    void Int(int index, std::int64_t value) override { sqlite3_bind_int64(stmt_, index, value); }
    void Double(int index, double value) override { sqlite3_bind_double(stmt_, index, value); }
    void Text(int index, const std::string &value) override
    {
        sqlite3_bind_text(stmt_, index, value.data(), static_cast<int>(value.size()),
                          SQLITE_TRANSIENT);
    }
    double Run() override
    {
        double first = 0;
        bool seen = false;
        int code = 0;
        while ((code = sqlite3_step(stmt_)) == SQLITE_ROW)
        {
            if (!seen && sqlite3_column_type(stmt_, 0) != SQLITE_NULL)
            {
                first = sqlite3_column_double(stmt_, 0);
            }
            seen = true;
        }
        if (code != SQLITE_DONE)
        {
            Fail(sqlite3_errmsg(db_));
        }
        sqlite3_reset(stmt_);
        return first;
    }
    void Add() override { Run(); }
    void Flush() override {}

private:
    sqlite3 *db_ = nullptr;
    sqlite3_stmt *stmt_ = nullptr;
};

// perf's control FIFO: "enable" before the loop, "disable" after.
void Control(const char *command)
{
#ifndef _WIN32
    const char *fifo = std::getenv("PERF_CTL_FIFO");
    if (fifo == nullptr)
    {
        return;
    }
    const int fd = ::open(fifo, O_WRONLY);
    if (fd < 0)
    {
        return;
    }
    [[maybe_unused]] const ssize_t written = ::write(fd, command, std::strlen(command));
    ::close(fd);
    if (const char *ack = std::getenv("PERF_ACK_FIFO"))
    {
        const int afd = ::open(ack, O_RDONLY);
        char buffer[8];
        [[maybe_unused]] const ssize_t got = ::read(afd, buffer, sizeof(buffer));
        ::close(afd);
    }
#else
    (void)command;
#endif
}

struct Usage
{
    double user = 0;
    double system = 0;
    double max_rss_mb = 0;
};

Usage Now()
{
    Usage usage;
#ifndef _WIN32
    rusage r{};
    getrusage(RUSAGE_SELF, &r);
    usage.user =
        static_cast<double>(r.ru_utime.tv_sec) + static_cast<double>(r.ru_utime.tv_usec) / 1e6;
    usage.system =
        static_cast<double>(r.ru_stime.tv_sec) + static_cast<double>(r.ru_stime.tv_usec) / 1e6;
    usage.max_rss_mb = static_cast<double>(r.ru_maxrss) / 1024.0;
#endif
    return usage;
}

struct Options
{
    std::string engine = "mapsql";
    std::string layout = "row";
    std::string workload;
    std::int64_t rows = 1000000;
    std::int64_t iterations = -1; // -1: the workload's default
    std::int64_t warmup = -1;     // -1: a tenth of the iterations
    std::filesystem::path dir = "mapsql_profile_data";
    bool fresh = false;
    bool same_process = false;
    int threads = 0; // MapSQL's scan threads; 0 for its default (one per core)
};

Options Parse(int argc, char **argv)
{
    Options options;
    for (int i = 1; i < argc; ++i)
    {
        const std::string option = argv[i];
        if (option == "--fresh")
        {
            options.fresh = true;
            continue;
        }
        if (option == "--same-process")
        {
            options.same_process = true;
            continue;
        }
        if (option == "--version")
        {
#if defined(__clang__)
            std::printf("clang-%d\n", __clang_major__);
#elif defined(__GNUC__)
            std::printf("gcc-%d\n", __GNUC__);
#else
            std::printf("other\n");
#endif
            std::exit(0);
        }
        if (i + 1 >= argc)
        {
            Fail(option + " needs a value");
        }
        const std::string value = argv[++i];
        if (option == "--engine")
        {
            options.engine = value;
        }
        else if (option == "--layout")
        {
            options.layout = value;
        }
        else if (option == "--workload")
        {
            options.workload = value;
        }
        else if (option == "--rows")
        {
            options.rows = std::stoll(value);
        }
        else if (option == "--iterations")
        {
            options.iterations = std::stoll(value);
        }
        else if (option == "--warmup")
        {
            options.warmup = std::stoll(value);
        }
        else if (option == "--threads")
        {
            options.threads = std::stoi(value);
        }
        else if (option == "--dir")
        {
            options.dir = value;
        }
        else
        {
            Fail("unknown option " + option);
        }
    }
    if (options.workload.empty())
    {
        Fail("--workload is required: pk, index, range, update, group, filter, window, scan,"
             " prepare, load, batchload or insert1");
    }
    if (options.engine != "mapsql" && options.engine != "sqlite")
    {
        Fail("the engines are mapsql and sqlite");
    }
    return options;
}

std::unique_ptr<Engine> Open(const Options &options, const std::filesystem::path &path)
{
    if (options.engine == "sqlite")
    {
        return std::make_unique<Sqlite>(path.string());
    }
    return std::make_unique<Mapsql>(path.string(), options.threads);
}

void Remove(const std::filesystem::path &path)
{
    for (const char *suffix : {"", "-wal", "-shm", "-journal"})
    {
        std::filesystem::remove(path.string() + suffix);
    }
}

} // namespace

int main(int argc, char **argv)
{
    const Options options = Parse(argc, argv);
    const std::string &w = options.workload;
    const bool loads = w == "load" || w == "batchload" || w == "insert1";
    const std::string suffix =
        options.engine == "sqlite" || options.layout == "row"
            ? ""
            : " USING " + std::string(options.layout == "column" ? "COLUMN" : "PAX");
    std::filesystem::create_directories(options.dir);
    const std::filesystem::path path =
        options.dir / ((loads ? "load-" : "profile-") + options.engine + "-" +
                       (options.engine == "sqlite" ? "sqlite" : options.layout) + ".db");
    if (loads || options.fresh)
    {
        Remove(path);
    }
    const bool load_table = !loads && !std::filesystem::exists(path);
    std::unique_ptr<Engine> engine = Open(options, path);

    std::mt19937_64 rng(20261227);
    const auto pick = [&](std::int64_t n)
    {
        return static_cast<std::int64_t>(
            std::uniform_int_distribution<std::int64_t>(0, n - 1)(rng));
    };
    const std::int64_t rows = options.rows;
    const auto bind_row = [&](std::int64_t i)
    {
        const std::int64_t quantity = 1 + pick(10);
        const double price = 1.0 + static_cast<double>(pick(10000)) / 100.0;
        engine->Int(1, i);
        engine->Int(2, pick(rows / 10 + 1));
        engine->Int(3, pick(1000));
        engine->Text(4, kCategories[pick(10)]);
        engine->Text(5, kRegions[pick(4)]);
        engine->Int(6, quantity);
        engine->Double(7, price);
        engine->Double(8, price * static_cast<double>(quantity));
        engine->Int(9, i / 100);
        engine->Text(10, "order note " + std::to_string(i) + " with some words in it");
    };
    const auto load = [&](std::int64_t count, bool batches)
    {
        engine->Prepare("INSERT INTO sales VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
        engine->Exec("BEGIN");
        for (std::int64_t i = 0; i < count; ++i)
        {
            bind_row(i);
            if (batches)
            {
                engine->Add();
                if ((i + 1) % 1000 == 0)
                {
                    engine->Flush();
                }
            }
            else
            {
                engine->Run();
            }
        }
        if (batches)
        {
            engine->Flush();
        }
        engine->Exec("COMMIT");
    };
    if (load_table)
    {
        engine->Exec(kSalesTable + suffix);
        load(rows, true);
        engine->Exec("CREATE INDEX sales_customer ON sales (customer)");
        engine->Exec(options.engine == "sqlite"
                         ? "CREATE INDEX sales_day ON sales (day)"
                         : "CREATE INDEX sales_day ON sales USING zonemap (day)");
    }
    if (load_table && !options.same_process)
    {
        // As if opened by a new process: the state a load leaves behind doesn't count.
        engine.reset();
        engine = Open(options, path);
    }

    struct Workload
    {
        const char *sql; // prepared before the loop, or null
        std::int64_t iterations;
        std::function<double(std::int64_t)> step;
    };
    double sink = 0;
    Workload workload;
    if (w == "pk")
    {
        workload = {"SELECT amount FROM sales WHERE id = ?", 200000, [&](std::int64_t)
                    {
                        engine->Int(1, pick(rows));
                        return engine->Run();
                    }};
    }
    else if (w == "index")
    {
        workload = {"SELECT count(*) FROM sales WHERE customer = ?", 100000, [&](std::int64_t i)
                    {
                        engine->Int(1, i % (rows / 10 + 1));
                        return engine->Run();
                    }};
    }
    else if (w == "range")
    {
        workload = {"SELECT sum(quantity) FROM sales WHERE id BETWEEN ? AND ?", 20000,
                    [&](std::int64_t)
                    {
                        const std::int64_t from = pick(rows);
                        engine->Int(1, from);
                        engine->Int(2, from + 99);
                        return engine->Run();
                    }};
    }
    else if (w == "update")
    {
        engine->Exec("BEGIN");
        workload = {"UPDATE sales SET quantity = quantity + 1 WHERE id = ?", 20000,
                    [&](std::int64_t i)
                    {
                        engine->Int(1, (i * 7919) % rows);
                        return engine->Run();
                    }};
    }
    else if (w == "group")
    {
        workload = {"SELECT sum(amount), count(*), avg(price) FROM sales GROUP BY category"
                    " ORDER BY category",
                    10, [&](std::int64_t) { return engine->Run(); }};
    }
    else if (w == "filter")
    {
        workload = {"SELECT sum(amount) FROM sales WHERE region = 'north' AND quantity > 5", 20,
                    [&](std::int64_t) { return engine->Run(); }};
    }
    else if (w == "window")
    {
        workload = {"SELECT sum(amount) FROM sales WHERE day BETWEEN ? AND ?", 2000,
                    [&](std::int64_t)
                    {
                        const std::int64_t from = pick(std::max<std::int64_t>(1, rows / 100 - 10));
                        engine->Int(1, from);
                        engine->Int(2, from + 9);
                        return engine->Run();
                    }};
    }
    else if (w == "scan")
    {
        workload = {"SELECT count(*) FROM sales WHERE product = ?", 20, [&](std::int64_t i)
                    {
                        engine->Int(1, i % 1000);
                        return engine->Run();
                    }};
    }
    else if (w == "prepare")
    {
        // A new statement text each time: parse, bind, plan and run.
        workload = {nullptr, 50000, [&](std::int64_t i)
                    {
                        engine->Prepare("SELECT amount FROM sales WHERE id = " +
                                        std::to_string(i % rows));
                        return engine->Run();
                    }};
    }
    else if (w == "load" || w == "batchload")
    {
        engine->Exec(kSalesTable + suffix);
        workload = {nullptr, 1, [&](std::int64_t)
                    {
                        load(rows, w == "batchload");
                        return 0.0;
                    }};
    }
    else if (w == "insert1")
    {
        engine->Exec("CREATE TABLE log (id BIGINT, message TEXT)" + suffix);
        workload = {"INSERT INTO log VALUES (?, ?)", 300, [&](std::int64_t i)
                    {
                        engine->Int(1, i);
                        engine->Text(2, "event " + std::to_string(i));
                        return engine->Run();
                    }};
    }
    else
    {
        Fail("unknown workload " + w);
    }
    if (workload.sql != nullptr)
    {
        engine->Prepare(workload.sql);
    }
    const std::int64_t iterations =
        options.iterations >= 0 ? options.iterations : workload.iterations;
    const std::int64_t warmup = loads                 ? 0
                                : options.warmup >= 0 ? options.warmup
                                                      : iterations / 10 + 1;
    for (std::int64_t i = 0; i < warmup; ++i)
    {
        sink += workload.step(i);
    }
    Control("enable\n");
    const Usage before = Now();
    const auto start = std::chrono::steady_clock::now();
    for (std::int64_t i = 0; i < iterations; ++i)
    {
        sink += workload.step(warmup + i);
    }
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    const Usage after = Now();
    Control("disable\n");
    const double operations = loads && w != "insert1" ? static_cast<double>(rows * iterations)
                                                      : static_cast<double>(iterations);
    std::printf("%s %s %s: %lld rows, %lld iterations, %.3f s, %.1f ops/s (answer %.6g)\n",
                options.engine.c_str(),
                options.engine == "sqlite" ? "sqlite" : options.layout.c_str(), w.c_str(),
                static_cast<long long>(rows), static_cast<long long>(iterations), seconds,
                seconds > 0 ? operations / seconds : 0.0, sink);
    std::fprintf(stderr, "usage: user %.3f s, kernel %.3f s, max RSS %.1f MB\n",
                 after.user - before.user, after.system - before.system, after.max_rss_mb);
    return 0;
}
