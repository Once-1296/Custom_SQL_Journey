#include "engine/session.h"

#include "binder/binder.h"
#include "common/casting.h"
#include "common/source_text.h"
#include "execution/executor.h"
#include "parser/ast.h"
#include "parser/parser.h"
#include "planner/optimizer.h"
#include "storage/file.h"

#include <algorithm>
#include <set>

namespace mapsql
{
namespace
{

Status NotYet(std::string_view what, int part)
{
    return Status(ErrorCode::kNotSupported, std::string(what) + " arrive in Part " +
                                                std::to_string(part) + " of the roadmap");
}

// The part of the roadmap that runs each kind of statement, and how to call it.
Status NotSupported(const SyntaxNode *statement)
{
    switch (statement->Kind())
    {
    case NodeKind::kCreateViewStmt:
    case NodeKind::kDropViewStmt:
        return NotYet("views", 4);
    case NodeKind::kCreateIndexStmt:
    case NodeKind::kDropIndexStmt:
        return NotYet("indexes", 8);
    case NodeKind::kBeginStmt:
    case NodeKind::kCommitStmt:
    case NodeKind::kRollbackStmt:
    case NodeKind::kSavepointStmt:
    case NodeKind::kReleaseStmt:
        return NotYet("transactions", 9);
    case NodeKind::kCreateUserStmt:
    case NodeKind::kAlterUserStmt:
    case NodeKind::kDropUserStmt:
    case NodeKind::kCreateRoleStmt:
    case NodeKind::kDropRoleStmt:
    case NodeKind::kGrantStmt:
    case NodeKind::kRevokeStmt:
        return NotYet("users, roles and privileges", 10);
    default:
        return NotYet("scripting statements (variables, control flow, functions and procedures)",
                      5);
    }
}

// A table name: one part, since MapSQL has no schemas yet.
Result<std::string> TableName(const std::optional<ast::NameChain> &chain)
{
    if (!chain)
    {
        return Status(ErrorCode::kSyntaxError, "a table name is missing");
    }
    const std::vector<ast::Name> parts = chain->Parts();
    if (parts.size() != 1)
    {
        return Status(ErrorCode::kNotSupported, "qualified names such as " +
                                                    std::string(chain->Syntax()->Text()) +
                                                    " aren't supported yet; MapSQL has no schemas");
    }
    return parts[0].Value();
}

std::string Trim(std::string_view text)
{
    const std::size_t first = text.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos)
    {
        return "";
    }
    const std::size_t last = text.find_last_not_of(" \t\r\n");
    return std::string(text.substr(first, last - first + 1));
}

Result<std::string> ReadTextFile(const std::string &path)
{
    Result<std::unique_ptr<File>> file = OpenOsFile(path, OpenMode::kOpenExisting);
    if (!file.IsOk())
    {
        return Status(file.GetStatus().Code(),
                      "can't read the layout file: " + file.GetStatus().Message());
    }
    MAPSQL_ASSIGN_OR_RETURN(const std::uint64_t size, (*file)->Size());
    std::string text(static_cast<std::size_t>(size), '\0');
    MAPSQL_RETURN_IF_ERROR(
        (*file)->ReadAt(0, std::as_writable_bytes(std::span(text.data(), text.size()))));
    return text;
}

// The layout a layout clause names: a built-in one, inline JSON (text starting with `{`), or a
// JSON file; the default layout if there is no clause.
Result<Layout> ResolveLayout(const std::optional<std::string> &text,
                             const std::optional<ast::Name> &built_in,
                             std::span<const std::string> columns,
                             std::string_view default_layout = "row")
{
    if (built_in)
    {
        return BuiltInLayout(built_in->Value(), columns.size());
    }
    if (!text)
    {
        return BuiltInLayout(default_layout, columns.size());
    }
    const std::string trimmed = Trim(*text);
    if (trimmed.starts_with('{'))
    {
        return ParseLayout(trimmed, columns);
    }
    MAPSQL_ASSIGN_OR_RETURN(const std::string json, ReadTextFile(*text));
    Result<Layout> layout = ParseLayout(json, columns);
    if (!layout.IsOk())
    {
        return Status(layout.GetStatus().Code(), *text + ": " + layout.GetStatus().Message());
    }
    return layout;
}

Result<StatementResult> CreateTable(Database &database, const ast::CreateTableStmt &statement,
                                    std::string_view default_layout)
{
    MAPSQL_ASSIGN_OR_RETURN(const std::string name, TableName(statement.Table()));
    if (database.FindTable(name) != nullptr && statement.IfNotExists())
    {
        return StatementResult{
            {}, {}, {}, std::nullopt, "the table " + name + " already exists; nothing to do"};
    }
    if (!statement.Constraints().empty())
    {
        return NotYet("table constraints (PRIMARY KEY, UNIQUE, CHECK, FOREIGN KEY)", 4);
    }
    TableSchema schema;
    schema.name = name;
    for (const ast::ColumnDef &definition : statement.Columns())
    {
        ColumnSchema column;
        if (!definition.Name() || !definition.Type() || !definition.Type()->BaseName())
        {
            return Status(ErrorCode::kSyntaxError, "a column definition is incomplete");
        }
        column.name = definition.Name()->Value();
        const ast::Name type_name = *definition.Type()->BaseName();
        const std::string written =
            type_name.IsQuoted() ? type_name.Value() : std::string(type_name.Syntax()->Text());
        MAPSQL_ASSIGN_OR_RETURN(column.type,
                                LogicalType::FromSql(written, definition.Type()->Arguments()));
        bool said_null = false;
        for (const SyntaxNode *constraint : definition.Constraints())
        {
            switch (constraint->Kind())
            {
            case NodeKind::kNotNullConstraint:
                column.not_null = true;
                break;
            case NodeKind::kNullConstraint:
                said_null = true;
                break;
            case NodeKind::kDefaultConstraint:
            {
                const std::vector<const SyntaxNode *> parts = constraint->ChildNodes();
                const auto expression = std::ranges::find_if(parts, [](const SyntaxNode *node)
                                                             { return isa<ast::Expr>(node); });
                if (expression == parts.end())
                {
                    return Status(ErrorCode::kSyntaxError, "DEFAULT needs a value");
                }
                column.default_sql = Trim((*expression)->Text());
                break;
            }
            default:
                return NotYet("column constraints other than NOT NULL and DEFAULT", 4);
            }
        }
        if (said_null && column.not_null)
        {
            return Status(ErrorCode::kInvalidArgument,
                          "the column " + column.name + " can't be both NULL and NOT NULL");
        }
        schema.columns.push_back(std::move(column));
    }
    std::vector<std::string> names;
    for (const ColumnSchema &column : schema.columns)
    {
        names.push_back(column.name);
    }
    const std::optional<ast::LayoutClause> clause = statement.Layout();
    MAPSQL_ASSIGN_OR_RETURN(Layout layout,
                            ResolveLayout(clause ? clause->LayoutText() : std::nullopt,
                                          clause ? clause->BuiltIn() : std::nullopt, names,
                                          default_layout));
    MAPSQL_RETURN_IF_ERROR(database.CreateTable(std::move(schema), std::move(layout)).GetStatus());
    return StatementResult{{}, {}, {}, std::nullopt, "CREATE TABLE"};
}

Result<StatementResult> DropTable(Database &database, const ast::DropTableStmt &statement)
{
    std::vector<std::string> names;
    for (const ast::NameChain &chain : statement.Tables())
    {
        MAPSQL_ASSIGN_OR_RETURN(std::string name, TableName(chain));
        if (database.FindTable(name) == nullptr)
        {
            if (statement.IfExists())
            {
                continue;
            }
            return Status(ErrorCode::kNotFound, "there is no table " + name);
        }
        names.push_back(std::move(name));
    }
    for (const std::string &name : std::set<std::string>(names.begin(), names.end()))
    {
        MAPSQL_RETURN_IF_ERROR(database.DropTable(name));
    }
    return StatementResult{{}, {}, {}, std::nullopt, "DROP TABLE"};
}

Result<StatementResult> AlterTable(Database &database, const ast::AlterTableStmt &statement)
{
    MAPSQL_ASSIGN_OR_RETURN(const std::string name, TableName(statement.Table()));
    const std::optional<ast::SetLayout> set_layout = ast::SetLayout::Cast(statement.Action());
    if (!set_layout)
    {
        return NotYet("ALTER TABLE actions other than SET LAYOUT", 4);
    }
    const Table *table = database.FindTable(name);
    if (table == nullptr)
    {
        return Status(ErrorCode::kNotFound, "there is no table " + name);
    }
    MAPSQL_ASSIGN_OR_RETURN(
        Layout layout,
        ResolveLayout(set_layout->LayoutText(), set_layout->BuiltIn(), table->ColumnNames()));
    MAPSQL_RETURN_IF_ERROR(database.ChangeLayout(name, std::move(layout)));
    return StatementResult{{}, {}, {}, std::nullopt, "ALTER TABLE"};
}

Result<StatementResult> Show(Database &database, const ast::ShowStmt &statement)
{
    const std::optional<ast::ShowStmt::What> what = statement.GetWhat();
    if (!what)
    {
        return Status(ErrorCode::kSyntaxError, "SHOW what?");
    }
    StatementResult result;
    if (*what == ast::ShowStmt::What::kTables)
    {
        result.columns = {"name", "layout", "rows"};
        result.types = {LogicalType::Text(), LogicalType::Text(), LogicalType::BigInt()};
        for (const Table *table : database.Tables())
        {
            result.rows.push_back(
                {Value::Text(table->Name()),
                 Value::Text(std::string(LayoutKindName(table->GetLayout().kind))),
                 Value::BigInt(static_cast<std::int64_t>(table->RowCount()))});
        }
        return result;
    }
    MAPSQL_ASSIGN_OR_RETURN(const std::string name, TableName(statement.Table()));
    const Table *table = database.FindTable(name);
    if (table == nullptr)
    {
        return Status(ErrorCode::kNotFound, "there is no table " + name);
    }
    if (*what == ast::ShowStmt::What::kLayout)
    {
        MAPSQL_ASSIGN_OR_RETURN(result.text, database.LayoutJson(name, true));
        return result;
    }
    result.columns = {"name", "type", "nullable", "default"};
    result.types = {LogicalType::Text(), LogicalType::Text(), LogicalType::Text(),
                    LogicalType::Text()};
    for (const ColumnSchema &column : table->Columns())
    {
        result.rows.push_back({Value::Text(column.name), Value::Text(column.type.ToString()),
                               Value::Text(column.not_null ? "no" : "yes"),
                               column.default_sql ? Value::Text(*column.default_sql)
                                                  : Value::Null(LogicalType::Text())});
    }
    return result;
}

// Binds a statement that has a plan: a query, INSERT, UPDATE or DELETE.
Result<BoundQuery> BindPlanned(Database &database, const SyntaxNode *statement)
{
    Binder binder(database);
    switch (statement->Kind())
    {
    case NodeKind::kQueryStmt:
    {
        const std::optional<ast::Query> query =
            ast::Query::Cast(statement->ChildOfKind(NodeKind::kQuery));
        if (!query)
        {
            return Status(ErrorCode::kSyntaxError, "the query is incomplete");
        }
        return binder.BindQuery(*query);
    }
    case NodeKind::kInsertStmt:
        return binder.BindInsert(ast::InsertStmt(statement));
    case NodeKind::kUpdateStmt:
        return binder.BindUpdate(ast::UpdateStmt(statement));
    case NodeKind::kDeleteStmt:
        return binder.BindDelete(ast::DeleteStmt(statement));
    default:
        return NotSupported(statement);
    }
}

std::string_view ChangeWord(NodeKind kind) noexcept
{
    switch (kind)
    {
    case NodeKind::kInsertStmt:
        return "INSERT";
    case NodeKind::kUpdateStmt:
        return "UPDATE";
    default:
        return "DELETE";
    }
}

Result<StatementResult> RunPlanned(Database &database, const SyntaxNode *statement)
{
    MAPSQL_ASSIGN_OR_RETURN(BoundQuery bound, BindPlanned(database, statement));
    bound.plan = Optimize(std::move(bound.plan));
    ExecutionContext context(&database, ExecutorPlanRunner());
    StatementResult result;
    std::uint64_t count = 0;
    MAPSQL_RETURN_IF_ERROR(RunPlan(*bound.plan, context,
                                   [&](const DataChunk &batch) -> Result<bool>
                                   {
                                       count += batch.size;
                                       if (bound.returns_rows)
                                       {
                                           for (std::size_t row = 0; row < batch.size; ++row)
                                           {
                                               result.rows.push_back(batch.Row(row));
                                           }
                                       }
                                       return true;
                                   }));
    if (bound.returns_rows)
    {
        result.columns = bound.names;
        result.types = bound.plan->Types();
    }
    if (statement->Kind() != NodeKind::kQueryStmt)
    {
        result.changed = count;
        result.text = std::string(ChangeWord(statement->Kind())) + " " + std::to_string(count);
    }
    return result;
}

// EXPLAIN: the optimized plan, one row per node, indented by depth.
Result<StatementResult> Explain(Database &database, const ast::ExplainStmt &explain)
{
    const SyntaxNode *statement = explain.Statement();
    if (statement == nullptr)
    {
        return Status(ErrorCode::kSyntaxError, "EXPLAIN needs a statement");
    }
    MAPSQL_ASSIGN_OR_RETURN(BoundQuery bound, BindPlanned(database, statement));
    bound.plan = Optimize(std::move(bound.plan));
    StatementResult result;
    result.columns = {"plan"};
    result.types = {LogicalType::Text()};
    const std::string plan = ExplainPlan(*bound.plan);
    for (std::size_t start = 0; start < plan.size();)
    {
        const std::size_t end = plan.find('\n', start);
        result.rows.push_back({Value::Text(plan.substr(start, end - start))});
        start = end == std::string::npos ? plan.size() : end + 1;
    }
    return result;
}

Result<StatementResult> Truncate(Database &database, const ast::TruncateStmt &statement)
{
    MAPSQL_ASSIGN_OR_RETURN(const std::string name, TableName(statement.Table()));
    Table *table = database.FindTable(name);
    if (table == nullptr)
    {
        return Status(ErrorCode::kNotFound, "there is no table " + name);
    }
    MAPSQL_RETURN_IF_ERROR(table->Truncate());
    return StatementResult{{}, {}, {}, std::nullopt, "TRUNCATE"};
}

} // namespace

Result<StatementResult> Session::Execute(const SyntaxNode *statement)
{
    Result<StatementResult> result = [&]() -> Result<StatementResult>
    {
        switch (statement->Kind())
        {
        case NodeKind::kCreateTableStmt:
            return CreateTable(database_, ast::CreateTableStmt(statement), default_layout_);
        case NodeKind::kDropTableStmt:
            return DropTable(database_, ast::DropTableStmt(statement));
        case NodeKind::kAlterTableStmt:
            return AlterTable(database_, ast::AlterTableStmt(statement));
        case NodeKind::kShowStmt:
            return Show(database_, ast::ShowStmt(statement));
        case NodeKind::kQueryStmt:
        case NodeKind::kInsertStmt:
        case NodeKind::kUpdateStmt:
        case NodeKind::kDeleteStmt:
            return RunPlanned(database_, statement);
        case NodeKind::kTruncateStmt:
            return Truncate(database_, ast::TruncateStmt(statement));
        case NodeKind::kExplainStmt:
            return Explain(database_, ast::ExplainStmt(statement));
        default:
            return NotSupported(statement);
        }
    }();
    const NodeKind kind = statement->Kind();
    if (result.IsOk() && kind != NodeKind::kShowStmt && kind != NodeKind::kQueryStmt &&
        kind != NodeKind::kExplainStmt)
    {
        MAPSQL_RETURN_IF_ERROR(database_.Flush());
    }
    return result;
}

Result<std::vector<StatementResult>> Session::Run(std::string_view sql)
{
    MAPSQL_ASSIGN_OR_RETURN(const SyntaxTree tree, ParseScript(sql));
    if (tree.HasErrors())
    {
        const Diagnostic &first = tree.Diagnostics()[0];
        const LineColumn where = LineIndex(tree.Source()).Locate(first.span.offset);
        return Status(ErrorCode::kSyntaxError, std::to_string(where.line) + ":" +
                                                   std::to_string(where.column) + ": " +
                                                   first.message);
    }
    std::vector<StatementResult> results;
    for (const SyntaxNode *statement : ast::Script(tree.Root()).Statements())
    {
        MAPSQL_ASSIGN_OR_RETURN(StatementResult result, Execute(statement));
        results.push_back(std::move(result));
    }
    return results;
}

} // namespace mapsql
