#pragma once

#include "catalog/database.h"
#include "common/function_ref.h"
#include "common/status.h"
#include "parser/syntax_tree.h"
#include "types/type.h"
#include "types/value.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mapsql
{

// What a statement produced: rows (for a query, SHOW TABLES or RETURNING), a count of changed rows
// (for INSERT, UPDATE and DELETE), and a piece of text (a confirmation such as "CREATE TABLE",
// "INSERT 3", or SHOW LAYOUT's JSON).
struct StatementResult
{
    std::vector<std::string> columns; // headings; empty when there are no rows
    std::vector<LogicalType> types;
    std::vector<std::vector<Value>> rows;
    std::optional<std::uint64_t> changed;
    std::string text;
};

// Runs statements against a database: scripts (variables, control flow, functions and
// procedures, through engine/interpreter.h), queries, INSERT, UPDATE, DELETE, TRUNCATE and EXPLAIN,
// and the statements that define and inspect tables: CREATE TABLE (columns with NOT NULL and
// DEFAULT, and a layout), DROP TABLE, ALTER TABLE ... SET LAYOUT, SHOW TABLES, SHOW COLUMNS and
// SHOW LAYOUT, and users, roles and privileges (GRANT, REVOKE), checking the connection's user's
// privileges (engine/privileges.h). Errors about a part of the statement carry its span
// (Status::Span).
//
// After each statement that changes the database, the session flushes it to its file.
class Interpreter;
struct StatementParameters;
class ScriptNames;
struct KeptPlan;

// A plan kept for one statement's text between runs, so that running a prepared statement again
// skips binding and optimizing. A connection keeps one per text it has cached. The plan is used
// again while the schema version, the parameters' types and the session's options are the same
// and the session has no script variables; privileges are checked on every run.
class PlanSlot
{
public:
    PlanSlot();
    ~PlanSlot();
    PlanSlot(PlanSlot &&) noexcept;
    PlanSlot &operator=(PlanSlot &&) noexcept;

    // Whether a plan is kept (for tests).
    bool HasPlan() const noexcept { return plan_ != nullptr; }

private:
    friend class Session;
    std::unique_ptr<KeptPlan> plan_;
};

// Receives each result a statement produces: a script statement (a loop, say) may produce many.
using ResultSink = std::function<void(StatementResult)>;

class Session
{
public:
    explicit Session(Database &database);
    // Rolls back a transaction in progress.
    ~Session();
    Session(const Session &) = delete;
    Session &operator=(const Session &) = delete;

    // The built-in layout (row, column or pax) of tables created without a layout clause; row
    // unless changed. Tests run the same statements under every layout this way.
    void SetDefaultLayout(std::string name) { default_layout_ = std::move(name); }

    // The user the session runs as: the server sets the one who logged in. A session without one
    // (in this process) acts as a superuser, since whoever opened the file has all of it anyway.
    void SetUser(std::string name)
    {
        user_ = name;
        database_.SetUser(std::move(name)); // privileges are checked for the connection's user
    }
    // Whether queries may read through indexes (on unless turned off): off, they scan every
    // table, which tests use to check that indexes never change a result.
    void SetUseIndexes(bool use) noexcept { use_indexes_ = use; }
    const std::optional<std::string> &User() const noexcept { return user_; }
    // Whether a BEGIN is waiting for its COMMIT or ROLLBACK.
    bool InTransaction() const noexcept { return in_transaction_; }
    // The plans bound and optimized for statements with a slot (a cache's), for tests and
    // diagnostics: a plan kept and run again doesn't count.
    std::uint64_t PlansMade() const noexcept { return plans_made_; }

    // Runs one statement of a parsed script, which must have no syntax errors, passing each
    // result it produces to `emit`. Variables declared at the top level last for the session.
    // With `slot`, a query, INSERT, UPDATE or DELETE keeps its plan there and uses it again on
    // later runs of the same statement text (the slot must belong to that text).
    Status Execute(const SyntaxNode *statement, const ResultSink &emit,
                   const StatementParameters *parameters = nullptr, PlanSlot *slot = nullptr);
    // Runs a query, INSERT, UPDATE or DELETE once for each row of parameter values, in order,
    // as one statement: if a row fails, nothing the batch did stays. One result: every row's
    // changes added up, and their rows. `parameters` are the statement's, numbered; their values
    // are set from each row. With rows of one set of types and a slot, a kept plan whose only
    // parameters are in its VALUES (INSERT ... VALUES (?, ...)) takes every row in one run.
    Status ExecuteBatch(const SyntaxNode *statement, const ResultSink &emit,
                        StatementParameters &parameters, std::span<const std::vector<Value>> rows,
                        PlanSlot *slot = nullptr);
    // The same, returning the last result (an empty one if there was none).
    Result<StatementResult> Execute(const SyntaxNode *statement);

    // Parses `sql` and runs its statements in order, stopping at the first error, and returns
    // every result. A syntax error is kSyntaxError, its message starting with the position:
    // "1:8: expected ...".
    Result<std::vector<StatementResult>> Run(std::string_view sql);

private:
    // A statement that isn't a scripting one (or a query node, for FOR), with a script's names.
    Result<StatementResult> RunSimple(const SyntaxNode *statement, const ScriptNames *names);
    // BEGIN, COMMIT, ROLLBACK [TO], SAVEPOINT and RELEASE.
    Result<StatementResult> RunTransactionStatement(const SyntaxNode *statement);
    // A planned statement through kept_slot_: its kept plan, or a new one kept for next time.
    Result<StatementResult> RunKept(const SyntaxNode *statement, const ScriptNames &names);
    // Runs `work` as one statement: a transaction of its own, or within one a savepoint that
    // undoes it if it fails.
    Status AsOneStatement(FunctionRef<Status()> work);

    Database &database_;
    std::optional<std::string> user_;
    bool use_indexes_ = true;
    std::string default_layout_ = "row";
    std::unique_ptr<Interpreter> interpreter_;
    bool in_transaction_ = false;
    struct NamedSavepoint
    {
        std::string name;
        std::size_t number; // the database's
    };
    std::vector<NamedSavepoint> savepoints_; // oldest first
    // While Execute runs a statement with a slot: the slot, the statement and its parameters.
    PlanSlot *kept_slot_ = nullptr;
    const SyntaxNode *kept_statement_ = nullptr;
    const StatementParameters *kept_parameters_ = nullptr;
    // A batch's rows of parameter values, for RunKept to run the kept plan with, and the
    // parameters it sets each row's values in when the rows must be bound one by one.
    std::span<const std::vector<Value>> kept_rows_;
    StatementParameters *kept_batch_ = nullptr;
    std::uint64_t plans_made_ = 0;
};

} // namespace mapsql
