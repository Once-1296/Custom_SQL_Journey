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

    Result<std::vector<std::string>> Prepare(std::string_view sql) override
    {
        return ParametersOf(sql);
    }

    Result<std::vector<StatementResult>> Execute(std::string_view sql,
                                                 std::span<const Value> parameters) override
    {
        return ExecuteOn(session_, sql, parameters, &cache_);
    }

    Result<std::optional<std::uint64_t>> RunScript(std::string_view sql) override
    {
        return RunScriptOn(session_, sql);
    }

    bool InTransaction() const override { return session_.InTransaction(); }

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

Result<std::vector<std::string>> ParametersOf(std::string_view sql)
{
    MAPSQL_ASSIGN_OR_RETURN(const SyntaxTree tree, ParseScript(sql));
    MAPSQL_ASSIGN_OR_RETURN(const SyntaxNode *statement, OnlyStatement(tree));
    MAPSQL_ASSIGN_OR_RETURN(const StatementParameters parameters, NumberParameters(statement));
    return parameters.names;
}

Result<std::shared_ptr<const SyntaxTree>> ParseCache::Get(std::string_view sql)
{
    if (const auto found = index_.find(sql); found != index_.end())
    {
        entries_.splice(entries_.begin(), entries_, found->second);
        return entries_.front().second;
    }
    MAPSQL_ASSIGN_OR_RETURN(SyntaxTree tree, ParseScript(sql));
    entries_.emplace_front(std::string(sql), std::make_shared<const SyntaxTree>(std::move(tree)));
    index_.emplace(entries_.front().first, entries_.begin());
    if (entries_.size() > kCapacity)
    {
        index_.erase(entries_.back().first);
        entries_.pop_back();
    }
    return entries_.front().second;
}

Result<std::vector<StatementResult>> ExecuteOn(Session &session, std::string_view sql,
                                               std::span<const Value> parameters, ParseCache *cache)
{
    std::shared_ptr<const SyntaxTree> cached;
    if (cache != nullptr)
    {
        MAPSQL_ASSIGN_OR_RETURN(cached, cache->Get(sql));
    }
    else
    {
        MAPSQL_ASSIGN_OR_RETURN(SyntaxTree parsed, ParseScript(sql));
        cached = std::make_shared<const SyntaxTree>(std::move(parsed));
    }
    const SyntaxTree &tree = *cached;
    MAPSQL_ASSIGN_OR_RETURN(const SyntaxNode *statement, OnlyStatement(tree));
    MAPSQL_ASSIGN_OR_RETURN(StatementParameters numbered, NumberParameters(statement));
    numbered.values.assign(parameters.begin(), parameters.end());
    std::vector<StatementResult> results;
    MAPSQL_RETURN_IF_ERROR(session.Execute(
        statement, [&](StatementResult result) { results.push_back(std::move(result)); },
        &numbered));
    return results;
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
