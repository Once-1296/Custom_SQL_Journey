// Loading data, and choosing its layout. The same rows (a wide sensor-reading table) are loaded
// three ways: a commit per row, one transaction for everything, and transactions of 1,000 rows;
// then the same report runs on the table stored row by row, column by column, and as PAX.
//
//     c++ -std=c++20 -O2 loader.cpp -I$MAPSQL/include -L$MAPSQL/lib -lmapsql -o loader
//     ./loader [ROWS]          (default 200000)

#include "mapsql.hpp"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <string>

using mapsql::cpp::Database;
using mapsql::cpp::Statement;

namespace
{

double Seconds(const std::function<void()> &work)
{
    const auto start = std::chrono::steady_clock::now();
    work();
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

std::string Fresh(const std::string &name)
{
    const std::string path = (std::filesystem::current_path() / name).string();
    std::filesystem::remove(path);
    std::filesystem::remove(path + "-wal");
    return path;
}

// One reading: a station, a time, and eight measurements.
void Bind(Statement &insert, long long i)
{
    insert.BindAll(i, i % 500, i / 500, 20.0 + (i % 97) * 0.1, 50.0 + (i % 53) * 0.5,
                   1000.0 + (i % 211), (i % 360) * 1.0, (i % 41) * 0.25, (i % 7) * 1.5,
                   i % 2 == 0 ? "ok" : "check", "reading " + std::to_string(i) + " from the field");
    insert.Run();
}

const char *kTable = "CREATE TABLE readings (id BIGINT PRIMARY KEY, station BIGINT, minute BIGINT,"
                     " temperature DOUBLE, humidity DOUBLE, pressure DOUBLE, wind_direction DOUBLE,"
                     " wind_speed DOUBLE, rain DOUBLE, status TEXT, note TEXT)";

} // namespace

int main(int argc, char **argv)
{
    const long long rows = argc > 1 ? std::stoll(argv[1]) : 200000;
    std::printf("### Loading %lld readings\n\n| How | rows/s |\n|---|---:|\n", rows);
    const long long one_by_one = std::min<long long>(rows, 2000); // a commit each is slow: sample
    {
        Database db = Database::Open("file:" + Fresh("load_each.db"));
        db.Exec(kTable);
        Statement insert =
            db.Prepare("INSERT INTO readings VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
        const double s = Seconds(
            [&]
            {
                for (long long i = 0; i < one_by_one; ++i)
                    Bind(insert, i);
            });
        std::printf("| a commit per row (each synced; %lld rows) | %.0f |\n", one_by_one,
                    one_by_one / s);
    }
    {
        Database db = Database::Open("file:" + Fresh("load_one.db"));
        db.Exec(kTable);
        Statement insert =
            db.Prepare("INSERT INTO readings VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
        const double s = Seconds(
            [&]
            {
                db.Transaction(
                    [&]
                    {
                        for (long long i = 0; i < rows; ++i)
                            Bind(insert, i);
                    });
            });
        std::printf("| one transaction | %.0f |\n", rows / s);
    }
    {
        Database db = Database::Open("file:" + Fresh("load_batches.db"));
        db.Exec(kTable);
        Statement insert =
            db.Prepare("INSERT INTO readings VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
        const double s = Seconds(
            [&]
            {
                for (long long start = 0; start < rows; start += 1000)
                {
                    mapsql::cpp::Transaction tx(db);
                    for (long long i = start; i < std::min(rows, start + 1000); ++i)
                        Bind(insert, i);
                    tx.Commit();
                }
            });
        std::printf("| transactions of 1,000 rows | %.0f |\n", rows / s);
    }

    std::printf("\n### The daily report on each layout\n\n| Layout | report (ms) | answer "
                "|\n|---|---:|---:|\n");
    for (const char *layout : {"row", "column", "pax"})
    {
        Database db = Database::Open("file:" + Fresh(std::string("layout_") + layout + ".db"));
        db.Exec(std::string(kTable) +
                (std::string(layout) == "row" ? "" : std::string(" USING ") + layout));
        Statement insert =
            db.Prepare("INSERT INTO readings VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
        db.Transaction(
            [&]
            {
                for (long long i = 0; i < rows; ++i)
                    Bind(insert, i);
            });
        // Reads three of the eleven columns: what a column layout is for.
        Statement report =
            db.Prepare("SELECT avg(temperature), max(wind_speed), sum(rain) FROM readings");
        double answer = 0;
        const double s = Seconds(
            [&]
            {
                for (int run = 0; run < 10; ++run)
                {
                    report.Step();
                    answer = report.Double(0);
                    report.Reset();
                }
            });
        std::printf("| %s | %.1f | %.4f |\n", layout, s / 10 * 1000, answer);
    }
    for (const char *name : {"load_each.db", "load_one.db", "load_batches.db", "layout_row.db",
                             "layout_column.db", "layout_pax.db"})
    {
        Fresh(name);
    }
    return 0;
}
