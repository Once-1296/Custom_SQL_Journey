// The real-data benchmark's driver (Part 9 of v3, tools/perf/realdata): one engine, in one
// process, either loads a dataset or runs one query, and prints what it did as one line of JSON.
// tools/perf/realdata/run.py runs it for every engine, query and core count, with a timeout, and
// checks that every engine gives the same answers.
//
//     mapsql_realbench --engine E --db DB --threads N --load DIR
//     mapsql_realbench --engine E --db DB --threads N --query FILE [--params FILE]
//                      [--repeat R] [--max-rows M]
//
// Engines: mapsql (row layout), mapsql-column, sqlite, and with MAPSQL_BENCH_RIVALS duckdb and
// postgres. DB is a file (a PostgreSQL connection string for postgres: run.py starts the
// cluster). --load DIR creates DIR/schema.sql's tables, adds DIR/<table>.tsv's rows (PostgreSQL's
// COPY text format) through the engine's own bulk path (MapSQL's batches, SQLite's prepared
// INSERT, DuckDB's appender, PostgreSQL's COPY), one transaction per 500,000 rows, then runs
// DIR/indexes.sql and gathers statistics. --query FILE runs one statement R times (3 by
// default); with --params, once for each line of the file (tab-separated values: digits bind as
// integers, anything else as text) in each of the R passes. The output has each pass's seconds
// and the rows of the last pass (at most M, 100,000 by default), numbers as JSON numbers.
//
// The statement may use two templates, for what the engines spell differently:
// {{date:1998-12-01}} is a date literal (text in SQLite, which has no dates) and {{year:EXPR}}
// the year of a date, as a BIGINT (MapSQL has no EXTRACT, SQLite no dates).

#include "mapsql.h"

#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <sqlite3.h>
#include <sstream>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#ifdef MAPSQL_BENCH_POSTGRES
#include <libpq-fe.h>
#endif
#ifdef MAPSQL_BENCH_DUCKDB
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#include <duckdb.h>
#endif

namespace
{

[[noreturn]] void Fail(const std::string &what)
{
    // As JSON, so run.py reports it with the engine and query.
    std::string escaped;
    for (const char c : what)
    {
        if (c == '"' || c == '\\')
        {
            escaped += '\\';
        }
        escaped += c == '\n' ? ' ' : c;
    }
    std::printf("{\"error\": \"%s\"}\n", escaped.c_str());
    std::exit(2);
}

std::string ReadFile(const std::string &path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
    {
        Fail("can't read " + path);
    }
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

double Now()
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// ----- Values ------------------------------------------------------------------------------

enum class Kind
{
    kInt,
    kDouble,
    kDecimal,
    kDate,
    kText,
};

// A result's value: NULL, an integer, a number or text.
using Cell = std::variant<std::monostate, std::int64_t, double, std::string>;

void AppendJson(std::string &out, const Cell &cell)
{
    if (std::holds_alternative<std::monostate>(cell))
    {
        out += "null";
    }
    else if (const auto *integer = std::get_if<std::int64_t>(&cell))
    {
        out += std::to_string(*integer);
    }
    else if (const auto *number = std::get_if<double>(&cell))
    {
        char text[32];
        std::snprintf(text, sizeof text, "%.17g", *number);
        out += text;
    }
    else
    {
        out += '"';
        for (const char signed_c : std::get<std::string>(cell))
        {
            const auto c = static_cast<unsigned char>(signed_c);
            if (c == '"' || c == '\\')
            {
                out += '\\';
                out += static_cast<char>(c);
            }
            else if (c < 0x20)
            {
                char escape[8];
                std::snprintf(escape, sizeof escape, "\\u%04x", c);
                out += escape;
            }
            else
            {
                out += static_cast<char>(c);
            }
        }
        out += '"';
    }
}

// A number engines print as text (a DECIMAL, a HUGEINT, PostgreSQL's NUMERIC): an integer when
// it is one that fits, else a double.
Cell NumberFromText(const std::string &text, bool integer)
{
    if (integer)
    {
        char *end = nullptr;
        errno = 0;
        const long long value = std::strtoll(text.c_str(), &end, 10);
        if (errno == 0 && *end == '\0')
        {
            return static_cast<std::int64_t>(value);
        }
    }
    return std::strtod(text.c_str(), nullptr);
}

// ----- The dataset's tables ----------------------------------------------------------------

struct Column
{
    std::string name;
    Kind kind;
};

struct TableSchema
{
    std::string name;
    std::string sql; // its CREATE TABLE statement
    std::vector<Column> columns;
};

Kind KindOf(std::string type)
{
    for (char &c : type)
    {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    if (type.starts_with("BIGINT") || type.starts_with("INTEGER") || type.starts_with("INT") ||
        type.starts_with("SMALLINT"))
    {
        return Kind::kInt;
    }
    if (type.starts_with("DOUBLE") || type.starts_with("REAL"))
    {
        return Kind::kDouble;
    }
    if (type.starts_with("DECIMAL") || type.starts_with("NUMERIC"))
    {
        return Kind::kDecimal;
    }
    if (type.starts_with("DATE"))
    {
        return Kind::kDate;
    }
    return Kind::kText;
}

std::string Trim(const std::string &text)
{
    const std::size_t begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos)
    {
        return "";
    }
    return text.substr(begin, text.find_last_not_of(" \t\r\n") - begin + 1);
}

// The statements of a file, split at semicolons (none inside the dataset's literals).
std::vector<std::string> Statements(const std::string &text)
{
    std::vector<std::string> statements;
    std::string current;
    for (const char c : text)
    {
        if (c == ';')
        {
            if (!Trim(current).empty())
            {
                statements.push_back(Trim(current));
            }
            current.clear();
        }
        else
        {
            current += c;
        }
    }
    if (!Trim(current).empty())
    {
        statements.push_back(Trim(current));
    }
    return statements;
}

// `CREATE TABLE name (column TYPE ..., ...)`, the only form schema.sql uses.
TableSchema ParseTable(const std::string &sql)
{
    TableSchema table;
    table.sql = sql;
    const std::size_t open = sql.find('(');
    std::istringstream head(sql.substr(0, open));
    std::string create, keyword;
    head >> create >> keyword >> table.name;
    std::string part;
    int depth = 0;
    const auto add = [&]
    {
        std::istringstream words(Trim(part));
        std::string name, type;
        words >> name >> type;
        // A table constraint, PRIMARY KEY (a, b), isn't a column.
        if (!name.empty() && name != "PRIMARY" && name != "UNIQUE" && name != "CONSTRAINT")
        {
            table.columns.push_back({name, KindOf(type)});
        }
        part.clear();
    };
    for (std::size_t i = open + 1; i < sql.size(); ++i)
    {
        const char c = sql[i];
        if (c == '(')
        {
            ++depth;
        }
        else if (c == ')' && depth-- == 0)
        {
            break;
        }
        if (c == ',' && depth == 0)
        {
            add();
            continue;
        }
        part += c;
    }
    add();
    return table;
}

// Reads a COPY text file a row at a time: fields split at tabs, escapes undone, \N as NULL.
class TsvReader
{
public:
    explicit TsvReader(const std::string &path) : in_(path, std::ios::binary)
    {
        if (!in_)
        {
            Fail("can't read " + path);
        }
    }

    bool Next(std::vector<std::optional<std::string>> &fields)
    {
        if (!std::getline(in_, line_))
        {
            return false;
        }
        fields.clear();
        std::string field;
        bool null = false;
        for (std::size_t i = 0; i <= line_.size(); ++i)
        {
            if (i == line_.size() || line_[i] == '\t')
            {
                fields.push_back(null ? std::nullopt : std::optional(field));
                field.clear();
                null = false;
                continue;
            }
            if (line_[i] == '\\' && i + 1 < line_.size())
            {
                const char next = line_[++i];
                switch (next)
                {
                case 't':
                    field += '\t';
                    break;
                case 'n':
                    field += '\n';
                    break;
                case 'r':
                    field += '\r';
                    break;
                case 'N':
                    null = true;
                    break;
                default:
                    field += next;
                    break;
                }
                continue;
            }
            field += line_[i];
        }
        return true;
    }

private:
    std::ifstream in_;
    std::string line_;
};

constexpr std::size_t kRowsPerTransaction = 500000;

// ----- Engines -----------------------------------------------------------------------------

class Engine
{
public:
    virtual ~Engine() = default;
    virtual void Exec(const std::string &sql) = 0;
    // Adds the rows of `path` to `table`; returns how many.
    virtual std::uint64_t Load(const TableSchema &table, const std::string &path) = 0;
    // Prepares `sql` (in this engine's dialect), then runs it once per call of Run with the
    // number it returns (0, 1, ... in the order statements are prepared).
    virtual std::size_t Prepare(const std::string &sql) = 0;
    // Runs prepared statement `which` with `values`, adding its rows to `rows` (up to
    // `max_rows` in all); returns how many rows it gave.
    virtual std::uint64_t Run(std::size_t which, const std::vector<std::string> &values,
                              std::vector<std::vector<Cell>> &rows, std::size_t max_rows) = 0;
    // The table's statement as this engine wants it.
    virtual std::string CreateTable(const TableSchema &table) { return table.sql; }
    // A statement with the templates and parameters spelled for this engine.
    virtual std::string Dialect(const std::string &sql) = 0;
};

bool IsInteger(const std::string &text)
{
    if (text.empty())
    {
        return false;
    }
    std::size_t i = text[0] == '-' ? 1 : 0;
    if (i == text.size())
    {
        return false;
    }
    for (; i < text.size(); ++i)
    {
        if (!std::isdigit(static_cast<unsigned char>(text[i])))
        {
            return false;
        }
    }
    return true;
}

// Replaces each {{name:argument}} with spell(name, argument).
std::string
ExpandTemplates(const std::string &sql,
                const std::function<std::string(const std::string &, const std::string &)> &spell)
{
    std::string out;
    std::size_t at = 0;
    while (true)
    {
        const std::size_t open = sql.find("{{", at);
        if (open == std::string::npos)
        {
            return out + sql.substr(at);
        }
        const std::size_t close = sql.find("}}", open);
        const std::size_t colon = sql.find(':', open);
        if (close == std::string::npos || colon == std::string::npos || colon > close)
        {
            Fail("a template without its end or argument in: " + sql);
        }
        out += sql.substr(at, open - at);
        out +=
            spell(sql.substr(open + 2, colon - open - 2), sql.substr(colon + 1, close - colon - 1));
        at = close + 2;
    }
}

// --- MapSQL

class Mapsql final : public Engine
{
public:
    Mapsql(const std::string &path, int threads, bool column) : column_(column)
    {
        // 4 GiB of cache, as every engine gets.
        const std::string uri =
            "file:" + path + "?cache_pages=1048576&threads=" + std::to_string(threads);
        if (mapsql_open(uri.c_str(), nullptr, &db_) != MAPSQL_OK)
        {
            Fail(std::string("can't open MapSQL: ") + mapsql_errmsg(db_));
        }
    }
    ~Mapsql() override
    {
        mapsql_finalize(stmt_);
        for (mapsql_stmt *stmt : stmts_)
        {
            mapsql_finalize(stmt);
        }
        mapsql_close(db_);
    }

    void Exec(const std::string &sql) override
    {
        if (mapsql_exec(db_, sql.c_str()) != MAPSQL_OK)
        {
            Fail("MapSQL: " + sql.substr(0, 200) + ": " + mapsql_errmsg(db_));
        }
    }

    std::string CreateTable(const TableSchema &table) override
    {
        return column_ ? table.sql + " USING COLUMN" : table.sql;
    }

    std::string Dialect(const std::string &sql) override
    {
        return ExpandTemplates(sql,
                               [](const std::string &name, const std::string &argument)
                               {
                                   return name == "date" ? "CAST('" + argument + "' AS DATE)"
                                                         : "CAST(substr(CAST(" + argument +
                                                               " AS TEXT), 1, 4) AS BIGINT)";
                               });
    }

    std::uint64_t Load(const TableSchema &table, const std::string &path) override
    {
        std::string sql = "INSERT INTO " + table.name + " VALUES (";
        for (std::size_t i = 0; i < table.columns.size(); ++i)
        {
            sql += i == 0 ? "?" : ", ?";
        }
        mapsql_finalize(stmt_);
        stmt_ = nullptr;
        if (mapsql_prepare(db_, std::string(sql + ")").c_str(), &stmt_) != MAPSQL_OK)
        {
            Fail("MapSQL: loading " + table.name + ": " + mapsql_errmsg(db_));
        }
        TsvReader reader(path);
        std::vector<std::optional<std::string>> fields;
        std::uint64_t rows = 0;
        const auto flush = [&]
        {
            if (mapsql_run_batch(stmt_) != MAPSQL_DONE)
            {
                Fail("MapSQL: loading " + table.name + ": " + mapsql_errmsg(db_));
            }
            mapsql_reset(stmt_);
        };
        Exec("BEGIN");
        while (reader.Next(fields))
        {
            for (std::size_t c = 0; c < table.columns.size(); ++c)
            {
                const int index = static_cast<int>(c) + 1;
                if (c >= fields.size() || !fields[c])
                {
                    mapsql_bind_null(stmt_, index);
                    continue;
                }
                const std::string &text = *fields[c];
                switch (table.columns[c].kind)
                {
                case Kind::kInt:
                    mapsql_bind_int64(stmt_, index, std::strtoll(text.c_str(), nullptr, 10));
                    break;
                case Kind::kDouble:
                    mapsql_bind_double(stmt_, index, std::strtod(text.c_str(), nullptr));
                    break;
                case Kind::kDecimal:
                    mapsql_bind_typed(stmt_, index, MAPSQL_TYPE_DECIMAL, text.c_str(),
                                      static_cast<int>(text.size()));
                    break;
                case Kind::kDate:
                    mapsql_bind_typed(stmt_, index, MAPSQL_TYPE_DATE, text.c_str(),
                                      static_cast<int>(text.size()));
                    break;
                case Kind::kText:
                    mapsql_bind_text(stmt_, index, text.data(), static_cast<int>(text.size()));
                    break;
                }
            }
            mapsql_add_batch(stmt_);
            if (++rows % 4096 == 0)
            {
                flush();
            }
            if (rows % kRowsPerTransaction == 0)
            {
                Exec("COMMIT");
                Exec("BEGIN");
            }
        }
        flush();
        Exec("COMMIT");
        return rows;
    }

    std::size_t Prepare(const std::string &sql) override
    {
        mapsql_stmt *stmt = nullptr;
        if (mapsql_prepare(db_, sql.c_str(), &stmt) != MAPSQL_OK)
        {
            Fail("MapSQL: " + sql.substr(0, 200) + ": " + mapsql_errmsg(db_));
        }
        stmts_.push_back(stmt);
        return stmts_.size() - 1;
    }

    std::uint64_t Run(std::size_t which, const std::vector<std::string> &values,
                      std::vector<std::vector<Cell>> &rows, std::size_t max_rows) override
    {
        mapsql_stmt *stmt = stmts_[which];
        mapsql_reset(stmt);
        for (std::size_t i = 0; i < values.size(); ++i)
        {
            const int index = static_cast<int>(i) + 1;
            if (IsInteger(values[i]))
            {
                mapsql_bind_int64(stmt, index, std::strtoll(values[i].c_str(), nullptr, 10));
            }
            else
            {
                mapsql_bind_text(stmt, index, values[i].data(), static_cast<int>(values[i].size()));
            }
        }
        std::uint64_t count = 0;
        int code = 0;
        while ((code = mapsql_step(stmt)) == MAPSQL_ROW)
        {
            ++count;
            if (rows.size() >= max_rows)
            {
                continue;
            }
            std::vector<Cell> &row = rows.emplace_back();
            for (int c = 0; c < mapsql_column_count(stmt); ++c)
            {
                if (mapsql_column_is_null(stmt, c))
                {
                    row.emplace_back();
                    continue;
                }
                switch (mapsql_column_type(stmt, c))
                {
                case MAPSQL_TYPE_BOOLEAN:
                case MAPSQL_TYPE_SMALLINT:
                case MAPSQL_TYPE_INTEGER:
                case MAPSQL_TYPE_BIGINT:
                    row.emplace_back(static_cast<std::int64_t>(mapsql_column_int64(stmt, c)));
                    break;
                case MAPSQL_TYPE_REAL:
                case MAPSQL_TYPE_DOUBLE:
                    row.emplace_back(mapsql_column_double(stmt, c));
                    break;
                case MAPSQL_TYPE_DECIMAL:
                    row.push_back(NumberFromText(mapsql_column_text(stmt, c), false));
                    break;
                default:
                    row.emplace_back(std::string(mapsql_column_text(stmt, c)));
                    break;
                }
            }
        }
        if (code != MAPSQL_DONE)
        {
            Fail(std::string("MapSQL: ") + mapsql_errmsg(db_));
        }
        return count;
    }

private:
    bool column_;
    mapsql_db *db_ = nullptr;
    mapsql_stmt *stmt_ = nullptr;      // loading's
    std::vector<mapsql_stmt *> stmts_; // Prepare's
};

// --- SQLite

class Sqlite final : public Engine
{
public:
    explicit Sqlite(const std::string &path)
    {
        if (sqlite3_open(path.c_str(), &db_) != SQLITE_OK)
        {
            Fail(std::string("can't open SQLite: ") + sqlite3_errmsg(db_));
        }
        // The durability MapSQL has (a synced log at every commit), and 4 GiB of cache.
        Exec("PRAGMA journal_mode = WAL; PRAGMA synchronous = FULL; PRAGMA cache_size = -4194304");
    }
    ~Sqlite() override
    {
        sqlite3_finalize(stmt_);
        for (sqlite3_stmt *stmt : stmts_)
        {
            sqlite3_finalize(stmt);
        }
        sqlite3_close(db_);
    }

    void Exec(const std::string &sql) override
    {
        char *error = nullptr;
        if (sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, &error) != SQLITE_OK)
        {
            const std::string message = error != nullptr ? error : "";
            sqlite3_free(error);
            Fail("SQLite: " + sql.substr(0, 200) + ": " + message);
        }
    }

    std::string Dialect(const std::string &sql) override
    {
        return ExpandTemplates(sql,
                               [](const std::string &name, const std::string &argument)
                               {
                                   return name == "date"
                                              ? "'" + argument + "'"
                                              : "CAST(substr(" + argument + ", 1, 4) AS INTEGER)";
                               });
    }

    std::uint64_t Load(const TableSchema &table, const std::string &path) override
    {
        std::string sql = "INSERT INTO " + table.name + " VALUES (";
        for (std::size_t i = 0; i < table.columns.size(); ++i)
        {
            sql += i == 0 ? "?" : ", ?";
        }
        sqlite3_finalize(stmt_);
        stmt_ = nullptr;
        if (sqlite3_prepare_v2(db_, std::string(sql + ")").c_str(), -1, &stmt_, nullptr) !=
            SQLITE_OK)
        {
            Fail("SQLite: loading " + table.name + ": " + sqlite3_errmsg(db_));
        }
        TsvReader reader(path);
        std::vector<std::optional<std::string>> fields;
        std::uint64_t rows = 0;
        Exec("BEGIN");
        while (reader.Next(fields))
        {
            for (std::size_t c = 0; c < table.columns.size(); ++c)
            {
                const int index = static_cast<int>(c) + 1;
                if (c >= fields.size() || !fields[c])
                {
                    sqlite3_bind_null(stmt_, index);
                    continue;
                }
                const std::string &text = *fields[c];
                switch (table.columns[c].kind)
                {
                case Kind::kInt:
                    sqlite3_bind_int64(stmt_, index, std::strtoll(text.c_str(), nullptr, 10));
                    break;
                case Kind::kDouble:
                case Kind::kDecimal:
                    sqlite3_bind_double(stmt_, index, std::strtod(text.c_str(), nullptr));
                    break;
                case Kind::kDate:
                case Kind::kText:
                    sqlite3_bind_text(stmt_, index, text.data(), static_cast<int>(text.size()),
                                      SQLITE_TRANSIENT);
                    break;
                }
            }
            if (sqlite3_step(stmt_) != SQLITE_DONE)
            {
                Fail("SQLite: loading " + table.name + ": " + sqlite3_errmsg(db_));
            }
            sqlite3_reset(stmt_);
            if (++rows % kRowsPerTransaction == 0)
            {
                Exec("COMMIT; BEGIN");
            }
        }
        Exec("COMMIT");
        return rows;
    }

    std::size_t Prepare(const std::string &sql) override
    {
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK)
        {
            Fail("SQLite: " + sql.substr(0, 200) + ": " + sqlite3_errmsg(db_));
        }
        stmts_.push_back(stmt);
        return stmts_.size() - 1;
    }

    std::uint64_t Run(std::size_t which, const std::vector<std::string> &values,
                      std::vector<std::vector<Cell>> &rows, std::size_t max_rows) override
    {
        sqlite3_stmt *stmt = stmts_[which];
        sqlite3_reset(stmt);
        for (std::size_t i = 0; i < values.size(); ++i)
        {
            const int index = static_cast<int>(i) + 1;
            if (IsInteger(values[i]))
            {
                sqlite3_bind_int64(stmt, index, std::strtoll(values[i].c_str(), nullptr, 10));
            }
            else
            {
                sqlite3_bind_text(stmt, index, values[i].data(), static_cast<int>(values[i].size()),
                                  SQLITE_TRANSIENT);
            }
        }
        std::uint64_t count = 0;
        int code = 0;
        while ((code = sqlite3_step(stmt)) == SQLITE_ROW)
        {
            ++count;
            if (rows.size() >= max_rows)
            {
                continue;
            }
            std::vector<Cell> &row = rows.emplace_back();
            for (int c = 0; c < sqlite3_column_count(stmt); ++c)
            {
                switch (sqlite3_column_type(stmt, c))
                {
                case SQLITE_NULL:
                    row.emplace_back();
                    break;
                case SQLITE_INTEGER:
                    row.emplace_back(static_cast<std::int64_t>(sqlite3_column_int64(stmt, c)));
                    break;
                case SQLITE_FLOAT:
                    row.emplace_back(sqlite3_column_double(stmt, c));
                    break;
                default:
                    row.emplace_back(
                        std::string(reinterpret_cast<const char *>(sqlite3_column_text(stmt, c)),
                                    static_cast<std::size_t>(sqlite3_column_bytes(stmt, c))));
                    break;
                }
            }
        }
        if (code != SQLITE_DONE)
        {
            Fail(std::string("SQLite: ") + sqlite3_errmsg(db_));
        }
        return count;
    }

private:
    sqlite3 *db_ = nullptr;
    sqlite3_stmt *stmt_ = nullptr;      // loading's
    std::vector<sqlite3_stmt *> stmts_; // Prepare's
};

#ifdef MAPSQL_BENCH_DUCKDB
// --- DuckDB

class Duckdb final : public Engine
{
public:
    Duckdb(const std::string &path, int threads)
    {
        if (duckdb_open(path.c_str(), &db_) != DuckDBSuccess ||
            duckdb_connect(db_, &conn_) != DuckDBSuccess)
        {
            Fail("can't open DuckDB at " + path);
        }
        Exec("SET threads = " + std::to_string(threads));
    }
    ~Duckdb() override
    {
        for (duckdb_prepared_statement &stmt : stmts_)
        {
            duckdb_destroy_prepare(&stmt);
        }
        duckdb_disconnect(&conn_);
        duckdb_close(&db_);
    }

    void Exec(const std::string &sql) override
    {
        duckdb_result result;
        if (duckdb_query(conn_, sql.c_str(), &result) != DuckDBSuccess)
        {
            const std::string error = duckdb_result_error(&result);
            duckdb_destroy_result(&result);
            Fail("DuckDB: " + sql.substr(0, 200) + ": " + error);
        }
        duckdb_destroy_result(&result);
    }

    std::string Dialect(const std::string &sql) override
    {
        return ExpandTemplates(sql,
                               [](const std::string &name, const std::string &argument)
                               {
                                   return name == "date" ? "DATE '" + argument + "'"
                                                         : "CAST(extract(year FROM " + argument +
                                                               ") AS BIGINT)";
                               });
    }

    std::uint64_t Load(const TableSchema &table, const std::string &path) override
    {
        duckdb_appender appender;
        if (duckdb_appender_create(conn_, nullptr, table.name.c_str(), &appender) != DuckDBSuccess)
        {
            Fail("DuckDB: no appender for " + table.name);
        }
        TsvReader reader(path);
        std::vector<std::optional<std::string>> fields;
        std::uint64_t rows = 0;
        while (reader.Next(fields))
        {
            for (std::size_t c = 0; c < table.columns.size(); ++c)
            {
                if (c >= fields.size() || !fields[c])
                {
                    duckdb_append_null(appender);
                    continue;
                }
                const std::string &text = *fields[c];
                switch (table.columns[c].kind)
                {
                case Kind::kInt:
                    duckdb_append_int64(appender, std::strtoll(text.c_str(), nullptr, 10));
                    break;
                case Kind::kDouble:
                    duckdb_append_double(appender, std::strtod(text.c_str(), nullptr));
                    break;
                default: // DECIMAL and DATE are cast from their text
                    duckdb_append_varchar_length(appender, text.data(),
                                                 static_cast<idx_t>(text.size()));
                    break;
                }
            }
            if (duckdb_appender_end_row(appender) != DuckDBSuccess)
            {
                Fail("DuckDB: loading " + table.name + ": " + duckdb_appender_error(appender));
            }
            ++rows;
        }
        if (duckdb_appender_destroy(&appender) != DuckDBSuccess)
        {
            Fail("DuckDB: loading " + table.name);
        }
        return rows;
    }

    std::size_t Prepare(const std::string &sql) override
    {
        duckdb_prepared_statement stmt = nullptr;
        if (duckdb_prepare(conn_, sql.c_str(), &stmt) != DuckDBSuccess)
        {
            const std::string error = duckdb_prepare_error(stmt);
            Fail("DuckDB: " + sql.substr(0, 200) + ": " + error);
        }
        stmts_.push_back(stmt);
        return stmts_.size() - 1;
    }

    std::uint64_t Run(std::size_t which, const std::vector<std::string> &values,
                      std::vector<std::vector<Cell>> &rows, std::size_t max_rows) override
    {
        duckdb_prepared_statement stmt = stmts_[which];
        for (std::size_t i = 0; i < values.size(); ++i)
        {
            const idx_t index = static_cast<idx_t>(i) + 1;
            if (IsInteger(values[i]))
            {
                duckdb_bind_int64(stmt, index, std::strtoll(values[i].c_str(), nullptr, 10));
            }
            else
            {
                duckdb_bind_varchar_length(stmt, index, values[i].data(),
                                           static_cast<idx_t>(values[i].size()));
            }
        }
        duckdb_result result;
        if (duckdb_execute_prepared(stmt, &result) != DuckDBSuccess)
        {
            const std::string error = duckdb_result_error(&result);
            duckdb_destroy_result(&result);
            Fail("DuckDB: " + error);
        }
        const idx_t count = duckdb_row_count(&result);
        const idx_t columns = duckdb_column_count(&result);
        for (idx_t r = 0; r < count && rows.size() < max_rows; ++r)
        {
            std::vector<Cell> &row = rows.emplace_back();
            for (idx_t c = 0; c < columns; ++c)
            {
                if (duckdb_value_is_null(&result, c, r))
                {
                    row.emplace_back();
                    continue;
                }
                switch (duckdb_column_type(&result, c))
                {
                case DUCKDB_TYPE_TINYINT:
                case DUCKDB_TYPE_SMALLINT:
                case DUCKDB_TYPE_INTEGER:
                case DUCKDB_TYPE_BIGINT:
                case DUCKDB_TYPE_BOOLEAN:
                    row.emplace_back(static_cast<std::int64_t>(duckdb_value_int64(&result, c, r)));
                    break;
                case DUCKDB_TYPE_HUGEINT:
                case DUCKDB_TYPE_UBIGINT:
                {
                    char *text = duckdb_value_varchar(&result, c, r);
                    row.push_back(NumberFromText(text, true));
                    duckdb_free(text);
                    break;
                }
                case DUCKDB_TYPE_FLOAT:
                case DUCKDB_TYPE_DOUBLE:
                case DUCKDB_TYPE_DECIMAL:
                    row.emplace_back(duckdb_value_double(&result, c, r));
                    break;
                default:
                {
                    char *text = duckdb_value_varchar(&result, c, r);
                    row.emplace_back(std::string(text));
                    duckdb_free(text);
                    break;
                }
                }
            }
        }
        duckdb_destroy_result(&result);
        return count;
    }

private:
    duckdb_database db_ = nullptr;
    duckdb_connection conn_ = nullptr;
    std::vector<duckdb_prepared_statement> stmts_;
};
#endif

#ifdef MAPSQL_BENCH_POSTGRES
// --- PostgreSQL

// `?` parameters numbered as $1, $2, ... (PostgreSQL), outside quotes.
std::string NumberParameters(const std::string &sql)
{
    std::string out;
    int parameter = 0;
    bool quoted = false;
    for (const char c : sql)
    {
        if (c == '\'')
        {
            quoted = !quoted;
        }
        if (c == '?' && !quoted)
        {
            out += "$" + std::to_string(++parameter);
            continue;
        }
        out += c;
    }
    return out;
}

class Postgres final : public Engine
{
public:
    Postgres(const std::string &conninfo, int threads)
    {
        conn_ = PQconnectdb(conninfo.c_str());
        if (PQstatus(conn_) != CONNECTION_OK)
        {
            Fail(std::string("can't connect to PostgreSQL: ") + PQerrorMessage(conn_));
        }
        // The leader and threads - 1 workers.
        Exec("SET max_parallel_workers_per_gather = " + std::to_string(threads - 1));
    }
    ~Postgres() override { PQfinish(conn_); }

    void Exec(const std::string &sql) override
    {
        PGresult *result = PQexec(conn_, sql.c_str());
        const ExecStatusType status = PQresultStatus(result);
        PQclear(result);
        if (status != PGRES_COMMAND_OK && status != PGRES_TUPLES_OK)
        {
            Fail("PostgreSQL: " + sql.substr(0, 200) + ": " + PQerrorMessage(conn_));
        }
    }

    std::string CreateTable(const TableSchema &table) override
    {
        std::string sql = table.sql;
        for (std::size_t at = 0; (at = sql.find(" DOUBLE", at)) != std::string::npos; at += 7)
        {
            sql.insert(at + 7, " PRECISION");
        }
        return sql;
    }

    std::string Dialect(const std::string &sql) override
    {
        return NumberParameters(ExpandTemplates(
            sql,
            [](const std::string &name, const std::string &argument)
            {
                return name == "date" ? "DATE '" + argument + "'"
                                      : "CAST(extract(year FROM " + argument + ") AS BIGINT)";
            }));
    }

    std::uint64_t Load(const TableSchema &table, const std::string &path) override
    {
        // The file is already in COPY's text format.
        PGresult *started = PQexec(conn_, ("COPY " + table.name + " FROM STDIN").c_str());
        const bool copying = PQresultStatus(started) == PGRES_COPY_IN;
        PQclear(started);
        if (!copying)
        {
            Fail("PostgreSQL: COPY " + table.name + ": " + PQerrorMessage(conn_));
        }
        std::ifstream in(path, std::ios::binary);
        std::vector<char> chunk(1 << 20);
        while (in)
        {
            in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
            const auto got = static_cast<int>(in.gcount());
            if (got > 0 && PQputCopyData(conn_, chunk.data(), got) != 1)
            {
                Fail("PostgreSQL: COPY " + table.name + ": " + PQerrorMessage(conn_));
            }
        }
        PQputCopyEnd(conn_, nullptr);
        PGresult *done = PQgetResult(conn_);
        const bool ok = PQresultStatus(done) == PGRES_COMMAND_OK;
        const std::uint64_t rows = ok ? std::strtoull(PQcmdTuples(done), nullptr, 10) : 0;
        PQclear(done);
        if (!ok)
        {
            Fail("PostgreSQL: COPY " + table.name + ": " + PQerrorMessage(conn_));
        }
        return rows;
    }

    std::size_t Prepare(const std::string &sql) override
    {
        const std::string name = "q" + std::to_string(prepared_++);
        PGresult *result = PQprepare(conn_, name.c_str(), sql.c_str(), 0, nullptr);
        const bool ok = PQresultStatus(result) == PGRES_COMMAND_OK;
        PQclear(result);
        if (!ok)
        {
            Fail("PostgreSQL: " + sql.substr(0, 200) + ": " + PQerrorMessage(conn_));
        }
        return prepared_ - 1;
    }

    std::uint64_t Run(std::size_t which, const std::vector<std::string> &values,
                      std::vector<std::vector<Cell>> &rows, std::size_t max_rows) override
    {
        std::vector<const char *> texts;
        for (const std::string &value : values)
        {
            texts.push_back(value.c_str());
        }
        const std::string name = "q" + std::to_string(which);
        PGresult *result = PQexecPrepared(conn_, name.c_str(), static_cast<int>(texts.size()),
                                          texts.data(), nullptr, nullptr, 0);
        const ExecStatusType status = PQresultStatus(result);
        if (status != PGRES_TUPLES_OK && status != PGRES_COMMAND_OK)
        {
            PQclear(result);
            Fail(std::string("PostgreSQL: ") + PQerrorMessage(conn_));
        }
        const int count = PQntuples(result);
        for (int r = 0; r < count && rows.size() < max_rows; ++r)
        {
            std::vector<Cell> &row = rows.emplace_back();
            for (int c = 0; c < PQnfields(result); ++c)
            {
                if (PQgetisnull(result, r, c))
                {
                    row.emplace_back();
                    continue;
                }
                const std::string text = PQgetvalue(result, r, c);
                switch (PQftype(result, c))
                {
                case 16: // boolean
                    row.emplace_back(static_cast<std::int64_t>(text == "t" ? 1 : 0));
                    break;
                case 20: // bigint, smallint, integer
                case 21:
                case 23:
                    row.push_back(NumberFromText(text, true));
                    break;
                case 700: // real, double precision, numeric
                case 701:
                case 1700:
                    row.push_back(NumberFromText(text, false));
                    break;
                default:
                    row.emplace_back(text);
                    break;
                }
            }
        }
        PQclear(result);
        return static_cast<std::uint64_t>(count);
    }

private:
    PGconn *conn_ = nullptr;
    std::size_t prepared_ = 0;
};
#endif

std::unique_ptr<Engine> Open(const std::string &engine, const std::string &db, int threads)
{
    if (engine == "mapsql" || engine == "mapsql-column")
    {
        return std::make_unique<Mapsql>(db, threads, engine == "mapsql-column");
    }
    if (engine == "sqlite")
    {
        return std::make_unique<Sqlite>(db);
    }
#ifdef MAPSQL_BENCH_DUCKDB
    if (engine == "duckdb")
    {
        return std::make_unique<Duckdb>(db, threads);
    }
#endif
#ifdef MAPSQL_BENCH_POSTGRES
    if (engine == "postgres")
    {
        return std::make_unique<Postgres>(db, threads);
    }
#endif
    Fail("no engine " + engine + " in this build");
}

// ----- What the driver does ----------------------------------------------------------------

void Load(Engine &engine, const std::string &dir, const std::string &name)
{
    std::string out = "{\"engine\": \"" + name + "\", \"tables\": {";
    const double start = Now();
    bool first = true;
    for (const std::string &statement : Statements(ReadFile(dir + "/schema.sql")))
    {
        const TableSchema table = ParseTable(statement);
        engine.Exec(engine.CreateTable(table));
        const double began = Now();
        const std::uint64_t rows = engine.Load(table, dir + "/" + table.name + ".tsv");
        char entry[256];
        std::snprintf(entry, sizeof entry, "%s\"%s\": {\"rows\": %llu, \"seconds\": %.3f}",
                      first ? "" : ", ", table.name.c_str(), static_cast<unsigned long long>(rows),
                      Now() - began);
        out += entry;
        first = false;
        std::fprintf(stderr, "%s: %s\n", name.c_str(), entry);
    }
    const double indexed = Now();
    for (const std::string &statement : Statements(ReadFile(dir + "/indexes.sql")))
    {
        engine.Exec(statement);
    }
    const double analyzed = Now();
    if (name == "sqlite" || name == "postgres")
    {
        engine.Exec("ANALYZE");
    }
    char tail[160];
    std::snprintf(tail, sizeof tail,
                  "}, \"index_seconds\": %.3f, \"analyze_seconds\": %.3f, \"seconds\": %.3f}",
                  analyzed - indexed, Now() - analyzed, Now() - start);
    std::printf("%s%s\n", out.c_str(), tail);
}

std::vector<std::vector<std::string>> ReadParams(const std::string &path)
{
    std::vector<std::vector<std::string>> lines;
    std::istringstream in(ReadFile(path));
    std::string line;
    while (std::getline(in, line))
    {
        std::vector<std::string> values;
        std::string value;
        std::istringstream fields(line);
        while (std::getline(fields, value, '\t'))
        {
            values.push_back(value);
        }
        lines.push_back(std::move(values));
    }
    return lines;
}

void Query(Engine &engine, const std::string &sql_path, const std::string &params_path, int repeat,
           std::size_t max_rows)
{
    // Several statements run as one transaction per execution, each taking its `?`s' values
    // from the line in turn (a like: the row, then its post's counter).
    std::vector<std::string> statements;
    for (const std::string &statement : Statements(ReadFile(sql_path)))
    {
        if (!Trim(statement).empty())
        {
            statements.push_back(Trim(statement));
        }
    }
    std::vector<std::vector<std::string>> params =
        params_path.empty() ? std::vector<std::vector<std::string>>{{}} : ReadParams(params_path);
    std::vector<std::size_t> counts;
    for (const std::string &statement : statements)
    {
        engine.Prepare(engine.Dialect(statement));
        counts.push_back(
            static_cast<std::size_t>(std::count(statement.begin(), statement.end(), '?')));
    }
    const bool transaction = statements.size() > 1;
    std::vector<std::string> part;
    std::vector<double> times;
    std::vector<std::vector<Cell>> rows;
    std::uint64_t count = 0;
    for (int pass = 0; pass < repeat; ++pass)
    {
        rows.clear();
        count = 0;
        const double start = Now();
        for (const std::vector<std::string> &values : params)
        {
            if (!transaction)
            {
                count += engine.Run(0, values, rows, max_rows);
                continue;
            }
            engine.Exec("BEGIN");
            std::size_t next = 0;
            for (std::size_t which = 0; which < statements.size(); ++which)
            {
                part.assign(values.begin() + static_cast<long>(next),
                            values.begin() + static_cast<long>(next + counts[which]));
                next += counts[which];
                count += engine.Run(which, part, rows, max_rows);
            }
            engine.Exec("COMMIT");
        }
        times.push_back(Now() - start);
    }
    std::string out = "{\"executions\": " + std::to_string(params.size()) + ", \"times\": [";
    for (std::size_t i = 0; i < times.size(); ++i)
    {
        char time[32];
        std::snprintf(time, sizeof time, "%s%.6f", i == 0 ? "" : ", ", times[i]);
        out += time;
    }
    out += "], \"row_count\": " + std::to_string(count) + ", \"rows\": [";
    for (std::size_t r = 0; r < rows.size(); ++r)
    {
        out += r == 0 ? "[" : ", [";
        for (std::size_t c = 0; c < rows[r].size(); ++c)
        {
            if (c > 0)
            {
                out += ", ";
            }
            AppendJson(out, rows[r][c]);
        }
        out += "]";
    }
    out += "]}";
    std::printf("%s\n", out.c_str());
}

} // namespace

int main(int argc, char **argv)
{
    std::map<std::string, std::string> options = {
        {"--threads", "1"}, {"--repeat", "3"}, {"--max-rows", "100000"}};
    for (int i = 1; i + 1 < argc; i += 2)
    {
        options[argv[i]] = argv[i + 1];
    }
    if (!options.contains("--engine") || !options.contains("--db") ||
        options.contains("--load") == options.contains("--query"))
    {
        std::fprintf(stderr, "usage: mapsql_realbench --engine E --db DB [--threads N] "
                             "(--load DIR | --query FILE [--params FILE] [--repeat R])\n");
        return 1;
    }
    const std::unique_ptr<Engine> engine =
        Open(options["--engine"], options["--db"], std::stoi(options["--threads"]));
    if (options.contains("--load"))
    {
        Load(*engine, options["--load"], options["--engine"]);
    }
    else
    {
        Query(*engine, options["--query"], options["--params"], std::stoi(options["--repeat"]),
              static_cast<std::size_t>(std::stoull(options["--max-rows"])));
    }
    return 0;
}
