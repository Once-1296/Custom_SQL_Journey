#include "client/connection.h"

#include "engine/parameters.h"
#include "parser/ast.h"
#include "parser/parser.h"

namespace mapsql
{
namespace
{

Status SyntaxErrorOf(const SyntaxTree &tree)
{
    const Diagnostic &first = tree.Diagnostics()[0];
    return Status(ErrorCode::kSyntaxError, first.message).WithSpan(first.span);
}

class EmbeddedConnection final : public Connection
{
public:
    explicit EmbeddedConnection(std::unique_ptr<Database> database)
        : database_(std::move(database)), session_(*database_)
    {
    }

    // Parsed into the cache, so that the first run finds the tree instead of parsing again.
    Result<std::vector<std::string>> Prepare(std::string_view sql) override
    {
        MAPSQL_ASSIGN_OR_RETURN(const std::shared_ptr<ParseCache::Entry> entry,
                                ParseCache::Statement(&cache_, sql));
        return entry->parameters.names;
    }

    Result<std::vector<StatementResult>> Execute(std::string_view sql,
                                                 std::span<const Value> parameters) override
    {
        return ExecuteOn(session_, sql, parameters, &cache_);
    }

    Result<StatementResult> ExecuteBatch(std::string_view sql,
                                         std::span<const std::vector<Value>> rows) override
    {
        return ExecuteBatchOn(session_, sql, rows, &cache_);
    }

    Result<std::optional<std::uint64_t>> RunScript(std::string_view sql) override
    {
        return RunScriptOn(session_, sql);
    }

    bool InTransaction() const override { return session_.InTransaction(); }

    Status Interrupt() override
    {
        database_->Interrupt();
        return Status::Ok();
    }

    Status SetStatementTimeout(std::chrono::milliseconds limit) override
    {
        database_->SetStatementTimeout(limit);
        return Status::Ok();
    }

private:
    std::unique_ptr<Database> database_;
    Session session_;
    ParseCache cache_;
};

} // namespace

Result<const SyntaxNode *> OnlyStatement(const SyntaxTree &tree)
{
    if (tree.HasErrors())
    {
        return SyntaxErrorOf(tree);
    }
    const std::vector<const SyntaxNode *> statements = ast::Script(tree.Root()).Statements();
    if (statements.size() != 1)
    {
        return Status(ErrorCode::kInvalidArgument,
                      statements.empty() ? "there is no statement to prepare"
                                         : "a prepared statement is one statement, not " +
                                               std::to_string(statements.size()) +
                                               "; run scripts with mapsql_exec");
    }
    return statements[0];
}

Result<std::shared_ptr<ParseCache::Entry>> ParseCache::Make(std::string_view sql)
{
    MAPSQL_ASSIGN_OR_RETURN(SyntaxTree tree, ParseScript(sql));
    return std::make_shared<Entry>(std::string(sql), std::move(tree));
}

Result<std::shared_ptr<ParseCache::Entry>> ParseCache::Get(std::string_view sql)
{
    if (const auto found = index_.find(sql); found != index_.end())
    {
        entries_.splice(entries_.begin(), entries_, found->second);
        return entries_.front();
    }
    MAPSQL_ASSIGN_OR_RETURN(std::shared_ptr<Entry> entry, Make(sql));
    entries_.push_front(std::move(entry));
    index_.emplace(entries_.front()->sql, entries_.begin());
    if (entries_.size() > kCapacity)
    {
        index_.erase(entries_.back()->sql);
        entries_.pop_back();
    }
    return entries_.front();
}

Result<std::shared_ptr<ParseCache::Entry>> ParseCache::Statement(ParseCache *cache,
                                                                 std::string_view sql)
{
    std::shared_ptr<Entry> entry;
    if (cache != nullptr)
    {
        MAPSQL_ASSIGN_OR_RETURN(entry, cache->Get(sql));
    }
    else
    {
        MAPSQL_ASSIGN_OR_RETURN(entry, Make(sql));
    }
    if (entry->statement == nullptr)
    {
        MAPSQL_ASSIGN_OR_RETURN(const SyntaxNode *statement, OnlyStatement(entry->tree));
        MAPSQL_ASSIGN_OR_RETURN(entry->parameters, NumberParameters(statement));
        entry->statement = statement;
    }
    return entry;
}

Result<std::vector<StatementResult>> ExecuteOn(Session &session, std::string_view sql,
                                               std::span<const Value> parameters, ParseCache *cache)
{
    MAPSQL_ASSIGN_OR_RETURN(const std::shared_ptr<ParseCache::Entry> entry,
                            ParseCache::Statement(cache, sql));
    entry->parameters.values.assign(parameters.begin(), parameters.end());
    std::vector<StatementResult> results;
    MAPSQL_RETURN_IF_ERROR(session.Execute(
        entry->statement, [&](StatementResult result) { results.push_back(std::move(result)); },
        &entry->parameters, cache != nullptr ? &entry->plan : nullptr));
    return results;
}

Result<StatementResult> ExecuteBatchOn(Session &session, std::string_view sql,
                                       std::span<const std::vector<Value>> rows, ParseCache *cache)
{
    MAPSQL_ASSIGN_OR_RETURN(const std::shared_ptr<ParseCache::Entry> entry,
                            ParseCache::Statement(cache, sql));
    StatementResult total;
    MAPSQL_RETURN_IF_ERROR(session.ExecuteBatch(
        entry->statement, [&](StatementResult result) { total = std::move(result); },
        entry->parameters, rows, cache != nullptr ? &entry->plan : nullptr));
    return total;
}

Result<std::optional<std::uint64_t>> RunScriptOn(Session &session, std::string_view sql)
{
    MAPSQL_ASSIGN_OR_RETURN(const SyntaxTree tree, ParseScript(sql));
    if (tree.HasErrors())
    {
        return SyntaxErrorOf(tree);
    }
    std::optional<std::uint64_t> changed;
    for (const SyntaxNode *statement : ast::Script(tree.Root()).Statements())
    {
        MAPSQL_RETURN_IF_ERROR(session.Execute(statement,
                                               [&](const StatementResult &result)
                                               {
                                                   if (result.changed)
                                                   {
                                                       changed = result.changed;
                                                   }
                                               }));
    }
    return changed;
}

Result<std::unique_ptr<Connection>> OpenEmbedded(const std::string &path,
                                                 const DatabaseOptions &options)
{
    MAPSQL_ASSIGN_OR_RETURN(std::unique_ptr<Database> database,
                            path.empty() ? Database::InMemory(options)
                                         : Database::OpenPath(path, options));
    return std::unique_ptr<Connection>(std::make_unique<EmbeddedConnection>(std::move(database)));
}

} // namespace mapsql
