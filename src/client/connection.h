#pragma once

// A connection to a database, as the C API sees one: in this process (embedded) or to a mapsqld
// server over the network. The C API (include/mapsql.h) works through this interface, so both
// modes behave alike.

#include "catalog/database.h"
#include "common/status.h"
#include "engine/parameters.h"
#include "engine/session.h"
#include "parser/syntax_tree.h"
#include "types/value.h"

#include <chrono>
#include <cstdint>
#include <list>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace mapsql
{

class Connection
{
public:
    virtual ~Connection() = default;

    // Checks that `sql` is one statement and returns its parameters' names, by number (empty for
    // a positional one).
    virtual Result<std::vector<std::string>> Prepare(std::string_view sql) = 0;
    // Runs one statement with its parameters' values (by number; missing ones are NULL), and
    // returns every result it produced.
    virtual Result<std::vector<StatementResult>> Execute(std::string_view sql,
                                                         std::span<const Value> parameters) = 0;
    // Runs one statement once for each row of parameter values, as one statement (all the rows
    // or, if one fails, none), and returns one result: the changes added up, and the rows.
    virtual Result<StatementResult> ExecuteBatch(std::string_view sql,
                                                 std::span<const std::vector<Value>> rows) = 0;
    // Runs every statement of a script, discarding rows; the changed-row count of the last
    // INSERT, UPDATE or DELETE in it, if any.
    virtual Result<std::optional<std::uint64_t>> RunScript(std::string_view sql) = 0;
    // Whether a BEGIN is waiting for its COMMIT or ROLLBACK, as of the last statement.
    virtual bool InTransaction() const = 0;
    // Stops the statement running on the connection, from any thread: it fails with
    // kInterrupted. kNotSupported for a server's connection: a server stops statements that
    // run past its own time limit (ServerLimits::statement_timeout).
    virtual Status Interrupt() = 0;
    // Each statement may run for at most `limit` (0: no limit); one that runs longer fails with
    // kInterrupted. kNotSupported for a server's connection, as above.
    virtual Status SetStatementTimeout(std::chrono::milliseconds limit) = 0;
};

// Opens a database in this process: `path` is a file (created if missing), or empty for memory.
Result<std::unique_ptr<Connection>> OpenEmbedded(const std::string &path,
                                                 const DatabaseOptions &options);

// The statement of a text that must hold exactly one, for Prepare and Execute; the syntax error
// (with its span) if it doesn't parse.
Result<const SyntaxNode *> OnlyStatement(const SyntaxTree &tree);

// What a connection keeps of the statements it ran last, by their text, so that running a
// prepared statement again (the usual way to insert many rows) doesn't parse, number its
// parameters, bind or optimize it again: the parse tree, the parameters, and the kept plan.
class ParseCache
{
public:
    struct Entry
    {
        Entry(std::string text, SyntaxTree parsed) : sql(std::move(text)), tree(std::move(parsed))
        {
        }

        std::string sql;
        SyntaxTree tree;
        // Once the text is known to hold one statement: it, and its numbered parameters (whose
        // values each run sets).
        const SyntaxNode *statement = nullptr;
        StatementParameters parameters;
        PlanSlot plan;
    };

    // The entry for `sql`, parsed if it isn't cached; it stays valid while the caller holds it.
    Result<std::shared_ptr<Entry>> Get(std::string_view sql);
    // An entry that isn't cached (for a session without a cache).
    static Result<std::shared_ptr<Entry>> Make(std::string_view sql);
    // The entry for `sql` (from `cache`, or made when there is none), checked to hold one
    // statement, with that statement and its parameters set.
    static Result<std::shared_ptr<Entry>> Statement(ParseCache *cache, std::string_view sql);

private:
    static constexpr std::size_t kCapacity = 64;
    std::list<std::shared_ptr<Entry>> entries_; // the most recently used first
    std::unordered_map<std::string_view, std::list<std::shared_ptr<Entry>>::iterator> index_;
};

// Runs one statement with parameter values on a session: the embedded connection's Execute, and
// the server's. With a cache, a text run before is neither parsed nor planned again.
Result<std::vector<StatementResult>> ExecuteOn(Session &session, std::string_view sql,
                                               std::span<const Value> parameters,
                                               ParseCache *cache = nullptr);
// The same for a batch of parameter rows (Session::ExecuteBatch).
Result<StatementResult> ExecuteBatchOn(Session &session, std::string_view sql,
                                       std::span<const std::vector<Value>> rows,
                                       ParseCache *cache = nullptr);
// Runs a script on a session, stopping at the first error.
Result<std::optional<std::uint64_t>> RunScriptOn(Session &session, std::string_view sql);

} // namespace mapsql
