// The bindings benchmark in C++: MapSQL's header-only wrapper (mapsql.hpp) against SQLite's C API,
// which is what C++ programs use for SQLite.
//
//     bench mapsql|sqlite DB SPEC
//
// SPEC and the output as bench.py's. Each value is copied out (integers as int64, text as
// std::string), as a program keeping its rows would.

#include "mapsql.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <optional>
#include <sqlite3.h>
#include <sstream>
#include <string>
#include <variant>
#include <vector>

namespace
{

using Cell = std::variant<std::monostate, std::int64_t, double, std::string>;

struct Query
{
    std::string name;
    std::vector<std::optional<std::int64_t>> values;
    bool transaction;
    std::string sql;
};

std::vector<Query> ReadSpec(const std::string &path)
{
    std::vector<Query> queries;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line))
    {
        std::vector<std::string> fields;
        std::size_t at = 0;
        for (int i = 0; i < 3; ++i)
        {
            const std::size_t tab = line.find('\t', at);
            fields.push_back(line.substr(at, tab - at));
            at = tab + 1;
        }
        fields.push_back(line.substr(at));
        Query query{fields[0], {}, fields[2] == "1", fields[3]};
        if (fields[1] == "-")
        {
            query.values.emplace_back();
        }
        else
        {
            std::ifstream values(fields[1]);
            for (long long value = 0; values >> value;)
            {
                query.values.emplace_back(value);
            }
        }
        queries.push_back(std::move(query));
    }
    return queries;
}

struct Totals
{
    std::int64_t rows = 0;
    std::int64_t checksum = 0;

    void Add(const std::vector<Cell> &row)
    {
        ++rows;
        if (const auto *first = std::get_if<std::int64_t>(&row.front()))
        {
            checksum += *first;
        }
    }
};

Totals PassMapsql(mapsql::cpp::Database &db, const Query &query)
{
    mapsql::cpp::Statement statement = db.Prepare(query.sql);
    Totals totals;
    if (query.transaction)
    {
        db.Exec("BEGIN");
    }
    std::vector<Cell> row;
    for (const std::optional<std::int64_t> &value : query.values)
    {
        if (value)
        {
            statement.Bind(1, *value);
        }
        while (statement.Step())
        {
            row.clear();
            for (int c = 0; c < statement.ColumnCount(); ++c)
            {
                if (statement.IsNull(c))
                {
                    row.emplace_back();
                    continue;
                }
                switch (statement.ColumnType(c))
                {
                case MAPSQL_TYPE_BIGINT:
                case MAPSQL_TYPE_INTEGER:
                case MAPSQL_TYPE_SMALLINT:
                    row.emplace_back(statement.Int64(c));
                    break;
                case MAPSQL_TYPE_DOUBLE:
                case MAPSQL_TYPE_REAL:
                    row.emplace_back(statement.Double(c));
                    break;
                default:
                    row.emplace_back(*statement.Text(c));
                    break;
                }
            }
            totals.Add(row);
        }
        statement.Reset();
    }
    if (query.transaction)
    {
        db.Exec("COMMIT");
    }
    return totals;
}

Totals PassSqlite(sqlite3 *db, const Query &query)
{
    sqlite3_stmt *statement = nullptr;
    if (sqlite3_prepare_v2(db, query.sql.c_str(), -1, &statement, nullptr) != SQLITE_OK)
    {
        std::fprintf(stderr, "%s\n", sqlite3_errmsg(db));
        std::exit(1);
    }
    Totals totals;
    if (query.transaction)
    {
        sqlite3_exec(db, "BEGIN", nullptr, nullptr, nullptr);
    }
    std::vector<Cell> row;
    for (const std::optional<std::int64_t> &value : query.values)
    {
        if (value)
        {
            sqlite3_bind_int64(statement, 1, *value);
        }
        int code = 0;
        while ((code = sqlite3_step(statement)) == SQLITE_ROW)
        {
            row.clear();
            for (int c = 0; c < sqlite3_column_count(statement); ++c)
            {
                switch (sqlite3_column_type(statement, c))
                {
                case SQLITE_NULL:
                    row.emplace_back();
                    break;
                case SQLITE_INTEGER:
                    row.emplace_back(static_cast<std::int64_t>(sqlite3_column_int64(statement, c)));
                    break;
                case SQLITE_FLOAT:
                    row.emplace_back(sqlite3_column_double(statement, c));
                    break;
                default:
                    row.emplace_back(std::string(
                        reinterpret_cast<const char *>(sqlite3_column_text(statement, c)),
                        static_cast<std::size_t>(sqlite3_column_bytes(statement, c))));
                    break;
                }
            }
            totals.Add(row);
        }
        if (code != SQLITE_DONE)
        {
            std::fprintf(stderr, "%s\n", sqlite3_errmsg(db));
            std::exit(1);
        }
        sqlite3_reset(statement);
    }
    if (query.transaction)
    {
        sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr);
    }
    sqlite3_finalize(statement);
    return totals;
}

} // namespace

int main(int argc, char **argv)
{
    if (argc != 4)
    {
        std::fprintf(stderr, "usage: bench mapsql|sqlite DB SPEC\n");
        return 1;
    }
    const std::string store = argv[1];
    std::optional<mapsql::cpp::Database> mapsql_db;
    sqlite3 *sqlite_db = nullptr;
    if (store == "mapsql")
    {
        mapsql_db = mapsql::cpp::Database::Open(argv[2]);
    }
    else
    {
        sqlite3_open(argv[2], &sqlite_db);
    }
    for (const Query &query : ReadSpec(argv[3]))
    {
        double best = std::numeric_limits<double>::max();
        Totals totals;
        for (int pass = 0; pass < 3; ++pass)
        {
            const auto start = std::chrono::steady_clock::now();
            totals = mapsql_db ? PassMapsql(*mapsql_db, query) : PassSqlite(sqlite_db, query);
            best = std::min(
                best,
                std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
        }
        std::printf("%s\t%.6f\t%lld\t%lld\n", query.name.c_str(), best,
                    static_cast<long long>(totals.rows), static_cast<long long>(totals.checksum));
    }
    sqlite3_close(sqlite_db);
    return 0;
}
