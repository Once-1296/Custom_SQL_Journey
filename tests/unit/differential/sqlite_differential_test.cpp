// Differential testing against SQLite: random schemas, rows and queries, run on both, and the
// results compared. The queries stay in the part of SQL where the two agree, steering around the
// known differences (HANDOFF.md at the v3.0.0 tag, Part 4 step 11): no division or `%` by zero
// (guarded with nullif), no overflow (small numbers), no DECIMAL literals (SQLite's are REAL), no
// chains of set operations (SQLite gives them all one precedence), and LIKE made case-sensitive in
// SQLite.
//
// Each query also gets a metamorphic check on MapSQL alone, ternary logic partitioning (TLP): the
// rows of a query equal the rows where a predicate p is TRUE, plus those where NOT p is, plus
// those where p IS NULL.
//
// The default run is small; long campaigns use a release build and MAPSQL_TEST_SCALE (each unit
// is 200 queries). Failures print the seed, the schema, the rows and the query.

#include "client/connection.h"
#include "engine/session.h"
#include "support/random.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <random>
#include <sqlite3.h>
#include <string>
#include <vector>

namespace mapsql
{
namespace
{

// ----- Running SQL on both engines ------------------------------------------------------------

// Rows as text that both engines produce alike: NULL, integers in decimal, floats to 9 digits
// (so two summation orders agree), text quoted, booleans as 1 and 0.
using Rows = std::vector<std::string>;

std::string CanonicalFloat(double value)
{
    // Values this small are rounding noise of sums that cancel (the generator's numbers are
    // never this small), and two summation orders leave different noise.
    if (std::fabs(value) < 1e-9)
    {
        return "0";
    }
    char text[64];
    std::snprintf(text, sizeof(text), "%.9g", value);
    return text;
}

struct Outcome
{
    bool ok = false;
    std::string error;
    Rows rows;
};

class Sqlite
{
public:
    Sqlite()
    {
        sqlite3_open(":memory:", &db_);
        Exec("PRAGMA case_sensitive_like = ON");
    }
    ~Sqlite() { sqlite3_close(db_); }
    Sqlite(const Sqlite &) = delete;
    Sqlite &operator=(const Sqlite &) = delete;

    std::string Exec(const std::string &sql)
    {
        char *message = nullptr;
        if (sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, &message) != SQLITE_OK)
        {
            std::string error = message != nullptr ? message : "unknown error";
            sqlite3_free(message);
            return error;
        }
        return "";
    }

    Outcome Query(const std::string &sql)
    {
        Outcome outcome;
        sqlite3_stmt *statement = nullptr;
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &statement, nullptr) != SQLITE_OK)
        {
            outcome.error = sqlite3_errmsg(db_);
            return outcome;
        }
        int step = 0;
        while ((step = sqlite3_step(statement)) == SQLITE_ROW)
        {
            std::string row;
            for (int i = 0; i < sqlite3_column_count(statement); ++i)
            {
                row += i > 0 ? " | " : "";
                switch (sqlite3_column_type(statement, i))
                {
                case SQLITE_NULL:
                    row += "NULL";
                    break;
                case SQLITE_INTEGER:
                    row += std::to_string(sqlite3_column_int64(statement, i));
                    break;
                case SQLITE_FLOAT:
                    row += CanonicalFloat(sqlite3_column_double(statement, i));
                    break;
                default:
                    row += "'" +
                           std::string(
                               reinterpret_cast<const char *>(sqlite3_column_text(statement, i))) +
                           "'";
                    break;
                }
            }
            outcome.rows.push_back(std::move(row));
        }
        if (step != SQLITE_DONE)
        {
            outcome.error = sqlite3_errmsg(db_);
        }
        else
        {
            outcome.ok = true;
        }
        sqlite3_finalize(statement);
        return outcome;
    }

private:
    sqlite3 *db_ = nullptr;
};

std::string CanonicalValue(const Value &value)
{
    if (value.IsNull())
    {
        return "NULL";
    }
    switch (value.Type().Id())
    {
    case TypeId::kBoolean:
        return value.GetBoolean() ? "1" : "0";
    case TypeId::kSmallInt:
    case TypeId::kInteger:
    case TypeId::kBigInt:
        return std::to_string(value.GetInteger());
    case TypeId::kReal:
    case TypeId::kDouble:
        return CanonicalFloat(value.GetDouble());
    case TypeId::kText:
    case TypeId::kVarchar:
        return "'" + std::string(value.GetBytes()) + "'";
    default:
        return value.ToString();
    }
}

Outcome OutcomeOf(const Result<std::vector<StatementResult>> &results)
{
    Outcome outcome;
    if (!results.IsOk())
    {
        outcome.error = results.GetStatus().Message();
        return outcome;
    }
    outcome.ok = true;
    for (const std::vector<Value> &row : results->back().rows)
    {
        std::string text;
        for (std::size_t i = 0; i < row.size(); ++i)
        {
            text += (i > 0 ? " | " : "") + CanonicalValue(row[i]);
        }
        outcome.rows.push_back(std::move(text));
    }
    return outcome;
}

Outcome RunMapsql(Session &session, const std::string &sql)
{
    return OutcomeOf(session.Run(sql));
}

// As a prepared statement run twice through a connection's cache: the second run uses the plan
// the first one kept.
Outcome RunKept(Session &session, ParseCache &cache, const std::string &sql)
{
    static_cast<void>(ExecuteOn(session, sql, {}, &cache));
    return OutcomeOf(ExecuteOn(session, sql, {}, &cache));
}

Rows Sorted(Rows rows)
{
    std::sort(rows.begin(), rows.end());
    return rows;
}

// ----- Generating schemas, rows and queries --------------------------------------------------

enum class Kind
{
    kInt,
    kReal,
    kText,
    kBool,
};

struct Column
{
    std::string name;
    Kind kind;
};

struct TableInfo
{
    std::string name;
    std::vector<Column> columns;
    bool small_groups = false; // MapSQL stores it in row groups of 3
};

// A column an expression may use: its qualified name and kind.
struct Visible
{
    std::string sql;
    Kind kind;
};

class Generator
{
public:
    explicit Generator(std::uint64_t seed) : random_(seed) {}

    // Two or three tables of two to four columns.
    void MakeSchema()
    {
        tables_.clear();
        const int count = Between(2, 3);
        for (int t = 0; t < count; ++t)
        {
            TableInfo table{"t" + std::to_string(t), {}, Chance(0.3)};
            const int columns = Between(2, 4);
            for (int c = 0; c < columns; ++c)
            {
                const Kind kind = Pick<Kind>({Kind::kInt, Kind::kInt, Kind::kText, Kind::kReal});
                table.columns.push_back({"c" + std::to_string(c), kind});
            }
            tables_.push_back(std::move(table));
        }
    }

    std::vector<std::string> CreateStatements(bool sqlite) const
    {
        std::vector<std::string> statements;
        for (const TableInfo &table : tables_)
        {
            std::string sql = "CREATE TABLE " + table.name + " (";
            for (std::size_t i = 0; i < table.columns.size(); ++i)
            {
                const Kind kind = table.columns[i].kind;
                const char *type = kind == Kind::kInt    ? (sqlite ? "INTEGER" : "BIGINT")
                                   : kind == Kind::kReal ? (sqlite ? "REAL" : "DOUBLE")
                                                         : "TEXT";
                sql += (i > 0 ? ", " : "") + table.columns[i].name + " " + type;
            }
            // MapSQL's tables sometimes get tiny row groups, so zone maps have groups to skip.
            const std::string layout =
                table.small_groups ? R"( WITH LAYOUT '{"layout": "pax", "row_group_size": 3}')"
                                   : "";
            statements.push_back(sql + (sqlite ? ") STRICT" : ")" + layout));
        }
        return statements;
    }

    // MapSQL indexes of every kind on random columns: they must never change a result.
    std::vector<std::string> IndexStatements()
    {
        std::vector<std::string> statements;
        int made = 0;
        for (const TableInfo &table : tables_)
        {
            for (int n = Between(0, 2); n > 0; --n)
            {
                const std::string kind = Pick<std::string>({"btree", "btree", "hash", "zonemap"});
                const std::size_t first = random_() % table.columns.size();
                std::string columns = table.columns[first].name;
                if (kind == "btree" && Chance(0.3))
                {
                    columns += " DESC";
                }
                if (table.columns.size() > 1 && Chance(0.4))
                {
                    const std::size_t second = (first + 1) % table.columns.size();
                    columns += ", " + table.columns[second].name;
                }
                statements.push_back("CREATE INDEX i" + std::to_string(made++) + " ON " +
                                     table.name + " USING " + kind + " (" + columns + ")");
            }
        }
        return statements;
    }

    // Up to 12 rows per table, with NULLs.
    std::vector<std::string> InsertStatements()
    {
        std::vector<std::string> statements;
        for (const TableInfo &table : tables_)
        {
            const int rows = Between(0, 12);
            if (rows == 0)
            {
                continue;
            }
            std::string sql = "INSERT INTO " + table.name + " VALUES ";
            for (int r = 0; r < rows; ++r)
            {
                sql += r > 0 ? ", (" : "(";
                for (std::size_t c = 0; c < table.columns.size(); ++c)
                {
                    sql += (c > 0 ? ", " : "") +
                           (Chance(0.2) ? std::string("NULL") : Literal(table.columns[c].kind));
                }
                sql += ")";
            }
            statements.push_back(sql);
        }
        return statements;
    }

    struct Query
    {
        std::string sql;
        bool ordered = false; // the ORDER BY settles the order of every row
        // For TLP: the query without its WHERE, and the predicate to partition by.
        std::string tlp_base;
        std::string tlp_predicate;
    };

    Query MakeQuery()
    {
        const int shape = Between(0, 9);
        if (shape <= 4)
        {
            return SimpleQuery();
        }
        if (shape <= 6)
        {
            return AggregateQuery();
        }
        if (shape == 7)
        {
            return GlobalAggregateQuery();
        }
        return CompoundQuery();
    }

private:
    int Between(int low, int high)
    {
        return std::uniform_int_distribution<int>(low, high)(random_);
    }
    bool Chance(double p) { return std::bernoulli_distribution(p)(random_); }

    template <typename T>
    T Pick(std::initializer_list<T> choices)
    {
        return *(choices.begin() + Between(0, static_cast<int>(choices.size()) - 1));
    }

    std::string Literal(Kind kind)
    {
        switch (kind)
        {
        case Kind::kInt:
            return std::to_string(Between(-3, 9));
        case Kind::kReal:
            return Pick<std::string>({"0.5e0", "-1.25e0", "2e0", "1e1", "0e0", "3.75e0"});
        case Kind::kText:
            return Pick<std::string>({"'a'", "'b'", "'ab'", "'ba'", "''", "'A'", "'abc'"});
        case Kind::kBool:
            return Pick<std::string>({"TRUE", "FALSE"});
        }
        return "NULL";
    }

    // ----- FROM clauses: the visible columns, and the SQL --------------------------------

    struct From
    {
        std::string sql;
        std::vector<Visible> columns;
    };

    std::vector<Visible> ColumnsOf(const TableInfo &table, const std::string &alias)
    {
        std::vector<Visible> columns;
        for (const Column &column : table.columns)
        {
            columns.push_back({alias + "." + column.name, column.kind});
        }
        return columns;
    }

    From MakeFrom()
    {
        std::vector<std::size_t> order(tables_.size());
        for (std::size_t i = 0; i < order.size(); ++i)
        {
            order[i] = i;
        }
        std::shuffle(order.begin(), order.end(), random_);
        const int count = Pick<int>({1, 1, 2, 2, 2, 3});
        From from;
        if (Chance(0.15))
        {
            // A derived table: some columns of a table, filtered.
            const TableInfo &table = tables_[order[0]];
            std::string select;
            std::vector<Visible> columns;
            for (const Column &column : table.columns)
            {
                if (columns.empty() || Chance(0.6))
                {
                    select += (select.empty() ? "" : ", ") + table.name + "." + column.name +
                              " AS " + column.name;
                    columns.push_back({"d." + column.name, column.kind});
                }
            }
            const std::vector<Visible> inner = ColumnsOf(table, table.name);
            from.sql = "(SELECT " + select + " FROM " + table.name +
                       (Chance(0.5) ? " WHERE " + Bool(inner, 1, false) : std::string()) + ") AS d";
            from.columns = columns;
        }
        else
        {
            from.sql = tables_[order[0]].name;
            from.columns = ColumnsOf(tables_[order[0]], tables_[order[0]].name);
        }
        // What an ON condition may refer to: JOIN binds tighter than a comma, so after `a, b` a
        // join's ON sees b but not a (SQLite would let it see both).
        std::vector<Visible> joinable = from.columns;
        bool comma_used = false;
        for (int i = 1; i < count && static_cast<std::size_t>(i) < order.size(); ++i)
        {
            const TableInfo &table = tables_[order[static_cast<std::size_t>(i)]];
            std::vector<Visible> right = ColumnsOf(table, table.name);
            // After a comma, only commas: SQLite reads `a, b JOIN c` as `(a, b) JOIN c`, while
            // standard SQL (and MapSQL) reads `a, (b JOIN c)`, which differ for outer joins.
            const int join = comma_used ? 0 : Between(0, 9);
            comma_used = comma_used || join == 0;
            if (join == 0)
            {
                from.sql += ", " + table.name;
                joinable.clear();
            }
            else if (join == 1)
            {
                from.sql += " CROSS JOIN " + table.name;
            }
            else
            {
                const char *word = join <= 4   ? " JOIN "
                                   : join <= 6 ? " LEFT JOIN "
                                   : join == 7 ? " RIGHT JOIN "
                                               : " FULL JOIN ";
                std::vector<Visible> both = joinable;
                both.insert(both.end(), right.begin(), right.end());
                from.sql += word + table.name + " ON " + JoinCondition(joinable, right, both);
            }
            from.columns.insert(from.columns.end(), right.begin(), right.end());
            joinable.insert(joinable.end(), right.begin(), right.end());
        }
        return from;
    }

    // Usually an equality between the sides, sometimes with more conditions.
    std::string JoinCondition(const std::vector<Visible> &left, const std::vector<Visible> &right,
                              const std::vector<Visible> &both)
    {
        for (int attempt = 0; attempt < 8; ++attempt)
        {
            const Visible &a =
                left[static_cast<std::size_t>(Between(0, static_cast<int>(left.size()) - 1))];
            const Visible &b =
                right[static_cast<std::size_t>(Between(0, static_cast<int>(right.size()) - 1))];
            if (Comparable(a.kind, b.kind))
            {
                std::string condition = a.sql + " = " + b.sql;
                if (Chance(0.3))
                {
                    condition += " AND " + Bool(both, 1, false);
                }
                return condition;
            }
        }
        return Bool(both, 2, false);
    }

    static bool Comparable(Kind a, Kind b)
    {
        const bool a_number = a == Kind::kInt || a == Kind::kReal;
        const bool b_number = b == Kind::kInt || b == Kind::kReal;
        return a == b || (a_number && b_number);
    }

    // ----- Expressions -------------------------------------------------------------------

    std::string ColumnOf(Kind kind, const std::vector<Visible> &scope)
    {
        std::vector<const Visible *> matching;
        for (const Visible &column : scope)
        {
            if (column.kind == kind)
            {
                matching.push_back(&column);
            }
        }
        if (matching.empty())
        {
            return Literal(kind);
        }
        return matching[static_cast<std::size_t>(Between(0, static_cast<int>(matching.size()) - 1))]
            ->sql;
    }

    std::string Expr(Kind kind, const std::vector<Visible> &scope, int depth, bool subqueries)
    {
        if (kind == Kind::kBool)
        {
            return Bool(scope, depth, subqueries);
        }
        if (depth <= 0 || Chance(0.35))
        {
            return Chance(0.75) ? ColumnOf(kind, scope)
                                : (Chance(0.1) ? std::string("NULL") : Literal(kind));
        }
        const auto sub = [&](Kind k) { return Expr(k, scope, depth - 1, subqueries); };
        const int choice = Between(0, 12);
        if (choice == 0)
        {
            return "CASE WHEN " + Bool(scope, depth - 1, subqueries) + " THEN " + sub(kind) +
                   (Chance(0.7) ? " ELSE " + sub(kind) : std::string()) + " END";
        }
        if (choice == 1)
        {
            return "coalesce(" + sub(kind) + ", " + sub(kind) + ")";
        }
        if (choice == 2)
        {
            return "nullif(" + sub(kind) + ", " + sub(kind) + ")";
        }
        if (choice == 3 && subqueries && kind != Kind::kText)
        {
            return ScalarSubquery(kind, scope, depth);
        }
        if (choice == 4)
        {
            // The simple form: CASE x WHEN v THEN ... END
            const Kind operand = Pick({Kind::kInt, Kind::kText});
            std::string sql = "CASE " + Expr(operand, scope, depth - 1, subqueries);
            for (int i = Between(1, 2); i > 0; --i)
            {
                sql += " WHEN " + Literal(operand) + " THEN " + sub(kind);
            }
            return sql + (Chance(0.6) ? " ELSE " + sub(kind) : std::string()) + " END";
        }
        switch (kind)
        {
        case Kind::kInt:
            switch (Between(0, 8))
            {
            case 0:
                return "(" + sub(Kind::kInt) + " + " + sub(Kind::kInt) + ")";
            case 1:
                return "(" + sub(Kind::kInt) + " - " + sub(Kind::kInt) + ")";
            case 2:
                return "(" + sub(Kind::kInt) + " * " + sub(Kind::kInt) + ")";
            case 3:
                return "(" + sub(Kind::kInt) + " / nullif(" + sub(Kind::kInt) + ", 0))";
            case 4:
                return "(" + sub(Kind::kInt) + " % nullif(" + sub(Kind::kInt) + ", 0))";
            case 5:
                return "(- " + sub(Kind::kInt) + ")"; // a space: `--` would start a comment
            case 6:
                return "abs(" + sub(Kind::kInt) + ")";
            case 7:
                return "instr(" + sub(Kind::kText) + ", " + Literal(Kind::kText) + ")";
            default:
                return "length(" + sub(Kind::kText) + ")";
            }
        case Kind::kReal:
            switch (Between(0, 4))
            {
            case 0:
                return "(" + sub(Kind::kReal) + " + " + sub(Pick({Kind::kReal, Kind::kInt})) + ")";
            case 1:
                return "(" + sub(Kind::kReal) + " - " + sub(Kind::kReal) + ")";
            case 2:
                return "(" + sub(Kind::kReal) + " * " + sub(Kind::kReal) + ")";
            case 3:
                return "(" + sub(Kind::kReal) + " / nullif(" + sub(Kind::kReal) + ", 0e0))";
            default:
                return "abs(" + sub(Kind::kReal) + ")";
            }
        case Kind::kText:
            switch (Between(0, 6))
            {
            case 5:
                return Pick<std::string>({"ltrim(", "rtrim("}) + sub(Kind::kText) + ", 'a')";
            case 6:
                return "substr(" + sub(Kind::kText) + ", " + std::to_string(Between(1, 4)) + ")";
            case 0:
                return "(" + sub(Kind::kText) + " || " + sub(Kind::kText) + ")";
            case 1:
                return Pick<std::string>({"lower(", "upper("}) + sub(Kind::kText) + ")";
            case 2:
                return "substr(" + sub(Kind::kText) + ", " + std::to_string(Between(1, 3)) + ", " +
                       std::to_string(Between(0, 3)) + ")";
            case 3:
                return "replace(" + sub(Kind::kText) + ", 'a', 'x')";
            default:
                return "trim(" + sub(Kind::kText) + ")";
            }
        case Kind::kBool:
            break;
        }
        return Literal(kind);
    }

    std::string Bool(const std::vector<Visible> &scope, int depth, bool subqueries)
    {
        const auto any_kind = [&]
        { return Pick({Kind::kInt, Kind::kInt, Kind::kText, Kind::kReal}); };
        const int choice = depth <= 0 ? Between(0, 2) : Between(0, 14);
        switch (choice)
        {
        case 0:
        case 1:
        case 2:
        {
            const Kind kind = any_kind();
            const Kind other = kind == Kind::kText ? kind : Pick({Kind::kInt, Kind::kReal});
            return "(" + Expr(kind, scope, depth - 1, subqueries) + " " +
                   Pick<std::string>({"=", "<>", "<", "<=", ">", ">="}) + " " +
                   Expr(other, scope, depth - 1, subqueries) + ")";
        }
        case 3:
            return "(" + Expr(any_kind(), scope, depth - 1, subqueries) +
                   Pick<std::string>({" IS NULL)", " IS NOT NULL)"});
        case 4:
            return "(" + Bool(scope, depth - 1, subqueries) + " AND " +
                   Bool(scope, depth - 1, subqueries) + ")";
        case 5:
            return "(" + Bool(scope, depth - 1, subqueries) + " OR " +
                   Bool(scope, depth - 1, subqueries) + ")";
        case 6:
            return "(NOT " + Bool(scope, depth - 1, subqueries) + ")";
        case 7:
        {
            const Kind kind = Pick({Kind::kInt, Kind::kText});
            return "(" + Expr(kind, scope, depth - 1, subqueries) + (Chance(0.3) ? " NOT" : "") +
                   " BETWEEN " + Literal(kind) + " AND " + Literal(kind) + ")";
        }
        case 8:
        {
            const Kind kind = Pick({Kind::kInt, Kind::kText});
            std::string list = Literal(kind);
            for (int i = Between(0, 3); i > 0; --i)
            {
                list += ", " + (Chance(0.15) ? std::string("NULL") : Literal(kind));
            }
            return "(" + Expr(kind, scope, depth - 1, subqueries) + (Chance(0.3) ? " NOT" : "") +
                   " IN (" + list + "))";
        }
        case 9:
            return "(" + Expr(Kind::kText, scope, depth - 1, subqueries) +
                   (Chance(0.3) ? " NOT" : "") + " LIKE " +
                   Pick<std::string>({"'a%'", "'%b'", "'%a%'", "'_'", "'a_'", "'%'", "''"}) + ")";
        case 10:
        case 11:
            if (subqueries)
            {
                return SubqueryPredicate(scope, depth);
            }
            return Literal(Kind::kBool);
        case 13:
        {
            const Kind kind = any_kind();
            return "(" + Expr(kind, scope, depth - 1, subqueries) +
                   (Chance(0.5) ? " IS DISTINCT FROM " : " IS NOT DISTINCT FROM ") +
                   Expr(kind == Kind::kText ? kind : Pick({Kind::kInt, Kind::kReal}), scope,
                        depth - 1, subqueries) +
                   ")";
        }
        case 12:
            return "(" + Bool(scope, depth - 1, subqueries) +
                   Pick<std::string>(
                       {" IS TRUE)", " IS NOT TRUE)", " IS FALSE)", " IS NOT FALSE)"});
        default:
            return Literal(Kind::kBool);
        }
    }

    // A table for a subquery, under an alias no enclosing query uses.
    std::pair<std::string, std::vector<Visible>> SubqueryTable()
    {
        const TableInfo &table =
            tables_[static_cast<std::size_t>(Between(0, static_cast<int>(tables_.size()) - 1))];
        const std::string alias = "s" + std::to_string(next_alias_++);
        return {table.name + " AS " + alias, ColumnsOf(table, alias)};
    }

    // The inner query's condition, which may refer to the enclosing query's columns.
    std::string InnerWhere(const std::vector<Visible> &inner, const std::vector<Visible> &outer)
    {
        if (Chance(0.25))
        {
            return "";
        }
        std::vector<Visible> both = inner;
        if (Chance(0.7))
        {
            both.insert(both.end(), outer.begin(), outer.end());
        }
        return " WHERE " + Bool(both, 1, false);
    }

    std::string ScalarSubquery(Kind kind, const std::vector<Visible> &outer, int depth)
    {
        auto [table, inner] = SubqueryTable();
        std::string aggregate;
        if (kind == Kind::kInt && Chance(0.4))
        {
            aggregate = "count(*)";
        }
        else
        {
            const std::string column = ColumnOf(kind, inner);
            aggregate = Pick<std::string>({"max(", "min(", "sum("}) + column + ")";
        }
        (void)depth;
        return "(SELECT " + aggregate + " FROM " + table + InnerWhere(inner, outer) + ")";
    }

    std::string SubqueryPredicate(const std::vector<Visible> &outer, int depth)
    {
        auto [table, inner] = SubqueryTable();
        if (Chance(0.5))
        {
            return std::string(Chance(0.3) ? "(NOT EXISTS (" : "(EXISTS (") + "SELECT 1 FROM " +
                   table + InnerWhere(inner, outer) + "))";
        }
        const Kind kind = Pick({Kind::kInt, Kind::kText});
        return "(" + Expr(kind, outer, depth - 1, false) + (Chance(0.3) ? " NOT IN" : " IN") +
               " (SELECT " + ColumnOf(kind, inner) + " FROM " + table + InnerWhere(inner, outer) +
               "))";
    }

    // ----- Queries -----------------------------------------------------------------------

    static std::string OrderByAll(std::size_t columns)
    {
        std::string sql = " ORDER BY ";
        for (std::size_t i = 1; i <= columns; ++i)
        {
            sql += (i > 1 ? ", " : "") + std::to_string(i);
        }
        return sql;
    }

    std::string SelectList(const std::vector<Kind> &kinds, const std::vector<Visible> &scope,
                           bool subqueries)
    {
        std::string sql;
        for (std::size_t i = 0; i < kinds.size(); ++i)
        {
            sql += (i > 0 ? ", " : "") + Expr(kinds[i], scope, 2, subqueries);
        }
        return sql;
    }

    std::vector<Kind> RandomKinds()
    {
        std::vector<Kind> kinds;
        for (int i = Between(1, 3); i > 0; --i)
        {
            kinds.push_back(Pick({Kind::kInt, Kind::kInt, Kind::kText, Kind::kReal, Kind::kBool}));
        }
        return kinds;
    }

    Query SimpleQuery()
    {
        next_alias_ = 0;
        const From from = MakeFrom();
        const std::vector<Kind> kinds = RandomKinds();
        const bool distinct = Chance(0.2);
        const std::string select = std::string("SELECT ") + (distinct ? "DISTINCT " : "") +
                                   SelectList(kinds, from.columns, true) + " FROM " + from.sql;
        Query query;
        const std::string predicate = Bool(from.columns, 2, true);
        query.sql = select + (Chance(0.7) ? " WHERE " + predicate : std::string());
        if (!distinct)
        {
            query.tlp_base = select;
            query.tlp_predicate = predicate;
        }
        if (Chance(0.4))
        {
            query.sql += OrderByAll(kinds.size());
            query.ordered = true;
            if (Chance(0.5))
            {
                query.sql += " LIMIT " + std::to_string(Between(0, 5));
                if (Chance(0.4))
                {
                    query.sql += " OFFSET " + std::to_string(Between(0, 3));
                }
            }
        }
        return query;
    }

    std::string Aggregate(const std::vector<Visible> &scope)
    {
        const Kind kind = Pick({Kind::kInt, Kind::kInt, Kind::kReal, Kind::kText});
        const std::string argument = Expr(kind, scope, 1, false);
        if (kind == Kind::kText)
        {
            return Pick<std::string>({"min(", "max(", "count("}) + argument + ")";
        }
        switch (Between(0, 7))
        {
        case 0:
            return "count(*)";
        case 1:
            return "count(" + argument + ")";
        case 2:
            return "count(DISTINCT " + argument + ")";
        case 3:
            return "sum(" + argument + ")";
        case 4:
            return "avg(" + argument + ")";
        case 5:
            return "min(" + argument + ")";
        case 6:
            return "max(" + argument + ")";
        default:
            return kind == Kind::kInt ? "sum(DISTINCT " + argument + ")" : "max(" + argument + ")";
        }
    }

    Query AggregateQuery()
    {
        next_alias_ = 0;
        const From from = MakeFrom();
        std::vector<std::string> groups;
        for (int i = Between(1, 2); i > 0; --i)
        {
            groups.push_back(from.columns[static_cast<std::size_t>(Between(
                                              0, static_cast<int>(from.columns.size()) - 1))]
                                 .sql);
        }
        std::string select = "SELECT ";
        std::string group_by = " GROUP BY ";
        for (std::size_t i = 0; i < groups.size(); ++i)
        {
            select += (i > 0 ? ", " : "") + groups[i];
            group_by += (i > 0 ? ", " : "") + groups[i];
        }
        const int aggregates = Between(1, 2);
        for (int i = 0; i < aggregates; ++i)
        {
            select += ", " + Aggregate(from.columns);
        }
        Query query;
        query.sql = select + " FROM " + from.sql +
                    (Chance(0.5) ? " WHERE " + Bool(from.columns, 2, true) : std::string()) +
                    group_by;
        if (Chance(0.4))
        {
            query.sql += " HAVING " + Pick<std::string>({"count(*) > 1", "count(*) < 3",
                                                         "max(" + groups[0] + ") IS NOT NULL",
                                                         "min(" + groups[0] + ") IS NULL"});
        }
        if (Chance(0.5))
        {
            query.sql += OrderByAll(groups.size() + static_cast<std::size_t>(aggregates));
            query.ordered = true;
        }
        return query;
    }

    Query GlobalAggregateQuery()
    {
        next_alias_ = 0;
        const From from = MakeFrom();
        std::string select = "SELECT " + Aggregate(from.columns);
        for (int i = Between(0, 2); i > 0; --i)
        {
            select += ", " + Aggregate(from.columns);
        }
        Query query;
        query.sql = select + " FROM " + from.sql +
                    (Chance(0.6) ? " WHERE " + Bool(from.columns, 2, true) : std::string());
        return query;
    }

    Query CompoundQuery()
    {
        next_alias_ = 0;
        const std::vector<Kind> kinds = RandomKinds();
        const auto side = [&]
        {
            const From from = MakeFrom();
            return "SELECT " + SelectList(kinds, from.columns, false) + " FROM " + from.sql +
                   (Chance(0.5) ? " WHERE " + Bool(from.columns, 1, false) : std::string());
        };
        Query query;
        query.sql = side() +
                    Pick<std::string>({" UNION ", " UNION ALL ", " INTERSECT ", " EXCEPT "}) +
                    side();
        if (Chance(0.4))
        {
            query.sql += OrderByAll(kinds.size());
            query.ordered = true;
        }
        return query;
    }

    std::mt19937_64 random_;
    std::vector<TableInfo> tables_;
    int next_alias_ = 0;
};

// ----- The test ---------------------------------------------------------------------------------

TEST(SqliteDifferentialTest, RandomQueriesGiveTheSameRowsAsSqlite)
{
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    const std::uint64_t queries = 200 * test::TestScale();
    constexpr std::uint64_t kQueriesPerDatabase = 25;
    Generator generator(seed);
    std::mt19937_64 layouts(seed ^ 0x5bd1e995);
    std::uint64_t compared = 0;
    std::uint64_t skipped = 0;
    int failures = 0;
    std::unique_ptr<Database> database;
    std::unique_ptr<Session> session;
    std::unique_ptr<ParseCache> cache;
    std::unique_ptr<Sqlite> sqlite;
    std::string setup;
    for (std::uint64_t i = 0; i < queries && failures < 5; ++i)
    {
        if (i % kQueriesPerDatabase == 0)
        {
            generator.MakeSchema();
            database = Database::InMemory().Value();
            session = std::make_unique<Session>(*database);
            cache = std::make_unique<ParseCache>();
            session->SetDefaultLayout(
                std::vector<std::string>{"row", "column", "pax"}[layouts() % 3]);
            sqlite = std::make_unique<Sqlite>();
            setup.clear();
            const std::vector<std::string> mapsql_tables = generator.CreateStatements(false);
            const std::vector<std::string> sqlite_tables = generator.CreateStatements(true);
            for (std::size_t t = 0; t < mapsql_tables.size(); ++t)
            {
                ASSERT_TRUE(session->Run(mapsql_tables[t]).IsOk()) << mapsql_tables[t];
                ASSERT_EQ(sqlite->Exec(sqlite_tables[t]), "") << sqlite_tables[t];
                setup += mapsql_tables[t] + ";\n";
            }
            for (const std::string &insert : generator.InsertStatements())
            {
                const Status status = session->Run(insert).GetStatus();
                ASSERT_TRUE(status.IsOk()) << insert << ": " << status;
                ASSERT_EQ(sqlite->Exec(insert), "") << insert;
                setup += insert + ";\n";
            }
            for (const std::string &index : generator.IndexStatements())
            {
                const Status status = session->Run(index).GetStatus();
                ASSERT_TRUE(status.IsOk()) << index << ": " << status;
                setup += index + ";\n";
            }
        }
        const Generator::Query query = generator.MakeQuery();
        if (std::getenv("MAPSQL_DIFFERENTIAL_SHOW") != nullptr)
        {
            std::printf("%s;\n", query.sql.c_str());
        }
        const Outcome expected = sqlite->Query(query.sql);
        if (!expected.ok)
        {
            ++skipped; // outside what SQLite accepts; nothing to compare
            continue;
        }
        // With the indexes the optimizer picks, again reading every table in full, and on a
        // plan kept from an earlier run.
        const Outcome indexed = RunMapsql(*session, query.sql);
        session->SetUseIndexes(false);
        const Outcome scanned = RunMapsql(*session, query.sql);
        session->SetUseIndexes(true);
        const Outcome kept = RunKept(*session, *cache, query.sql);
        const auto matches = [&](const Outcome &outcome)
        {
            return outcome.ok && (query.ordered ? outcome.rows == expected.rows
                                                : Sorted(outcome.rows) == Sorted(expected.rows));
        };
        const bool same = matches(indexed) && matches(scanned) && matches(kept);
        const Outcome &actual = !matches(indexed) ? indexed : !matches(scanned) ? scanned : kept;
        ++compared;
        if (!same)
        {
            ++failures;
            std::string shown;
            const auto show = [&](const char *who, const Outcome &outcome)
            {
                shown += std::string(who) + ":";
                if (!outcome.ok)
                {
                    shown += " error: " + outcome.error + "\n";
                    return;
                }
                shown += " " + std::to_string(outcome.rows.size()) + " rows\n";
                for (std::size_t r = 0; r < outcome.rows.size() && r < 15; ++r)
                {
                    shown += "  " + outcome.rows[r] + "\n";
                }
            };
            show(&actual == &indexed   ? "MapSQL (with indexes)"
                 : &actual == &scanned ? "MapSQL (without indexes)"
                                       : "MapSQL (a kept plan)",
                 actual);
            show("SQLite", expected);
            ADD_FAILURE() << "query " << i << " differs\n" << setup << query.sql << ";\n" << shown;
            continue;
        }
        // TLP: the rows split by p, NOT p and p IS NULL add up to all of them.
        if (!query.tlp_base.empty())
        {
            const std::string &p = query.tlp_predicate;
            const Outcome all = RunMapsql(*session, query.tlp_base);
            Rows parts;
            bool parts_ok = all.ok;
            for (const std::string &where :
                 {"(" + p + ")", "(NOT (" + p + "))", "((" + p + ") IS NULL)"})
            {
                const Outcome part = RunMapsql(*session, query.tlp_base + " WHERE " + where);
                parts_ok = parts_ok && part.ok;
                parts.insert(parts.end(), part.rows.begin(), part.rows.end());
            }
            if (!parts_ok || Sorted(parts) != Sorted(all.rows))
            {
                ++failures;
                ADD_FAILURE() << "TLP fails for query " << i << "\n"
                              << setup << query.tlp_base << "\nWHERE " << p << ";\n"
                              << (all.ok ? "" : "error: " + all.error);
            }
        }
    }
    std::printf("[ differential ] %llu queries compared, %llu skipped\n",
                static_cast<unsigned long long>(compared),
                static_cast<unsigned long long>(skipped));
    if (failures == 0)
    {
        EXPECT_GT(compared, queries / 2) << "most queries should be comparable";
    }
}

} // namespace
} // namespace mapsql
