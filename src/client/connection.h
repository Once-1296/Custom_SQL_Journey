#pragma once

// A connection to a database, as the C API sees one: in this process (embedded) or to a mapsqld
// server over the network. The C API (include/mapsql.h) works through this interface, so both
// modes behave alike.

#include "catalog/database.h"
#include "common/status.h"
#include "engine/session.h"
#include "types/value.h"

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
    // Runs every statement of a script, discarding rows; the changed-row count of the last
    // INSERT, UPDATE or DELETE in it, if any.
    virtual Result<std::optional<std::uint64_t>> RunScript(std::string_view sql) = 0;
    // Whether a BEGIN is waiting for its COMMIT or ROLLBACK, as of the last statement.
    virtual bool InTransaction() const = 0;
};

// Opens a database in this process: `path` is a file (created if missing), or empty for memory.
Result<std::unique_ptr<Connection>> OpenEmbedded(const std::string &path,
                                                 const DatabaseOptions &options);

// The statement of a text that must hold exactly one, for Prepare and Execute; the syntax error
// (with its span) if it doesn't parse.
Result<const SyntaxNode *> OnlyStatement(const SyntaxTree &tree);

// The parse trees of the statements a connection ran last, by their text, so that running a
// prepared statement again (the usual way to insert many rows) doesn't parse it again.
class ParseCache
{
public:
    Result<std::shared_ptr<const SyntaxTree>> Get(std::string_view sql);

private:
    static constexpr std::size_t kCapacity = 64;
    using Entry = std::pair<std::string, std::shared_ptr<const SyntaxTree>>;
    std::list<Entry> entries_; // the most recently used first
    std::unordered_map<std::string_view, std::list<Entry>::iterator> index_;
};

// Runs one statement with parameter values on a session: the embedded connection's Execute, and
// the server's. With a cache, a text parsed before isn't parsed again.
Result<std::vector<StatementResult>> ExecuteOn(Session &session, std::string_view sql,
                                               std::span<const Value> parameters,
                                               ParseCache *cache = nullptr);
// Runs a script on a session, stopping at the first error.
Result<std::optional<std::uint64_t>> RunScriptOn(Session &session, std::string_view sql);
// The parameter names of one statement, for Prepare.
Result<std::vector<std::string>> ParametersOf(std::string_view sql);

} // namespace mapsql
