#include "engine/session.h"

#include "common/casting.h"
#include "common/source_text.h"
#include "parser/ast.h"
#include "parser/parser.h"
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
    case NodeKind::kQueryStmt:
        return NotYet("queries", 4);
    case NodeKind::kInsertStmt:
    case NodeKind::kUpdateStmt:
    case NodeKind::kDeleteStmt:
    case NodeKind::kTruncateStmt:
        return NotYet("INSERT, UPDATE, DELETE and TRUNCATE", 4);
    case NodeKind::kCreateViewStmt:
    case NodeKind::kDropViewStmt:
        return NotYet("views", 4);
    case NodeKind::kExplainStmt:
        return NotYet("EXPLAIN and query plans", 4);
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
// JSON file; the row layout if there is no clause.
Result<Layout> ResolveLayout(const std::optional<std::string> &text,
                             const std::optional<ast::Name> &built_in,
                             std::span<const std::string> columns)
{
    if (built_in)
    {
        return BuiltInLayout(built_in->Value(), columns.size());
    }
    if (!text)
    {
        return RowLayout(columns.size());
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

Result<StatementResult> CreateTable(Database &database, const ast::CreateTableStmt &statement)
{
    MAPSQL_ASSIGN_OR_RETURN(const std::string name, TableName(statement.Table()));
    if (database.FindTable(name) != nullptr && statement.IfNotExists())
    {
        return StatementResult{{}, {}, "the table " + name + " already exists; nothing to do"};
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
                                          clause ? clause->BuiltIn() : std::nullopt, names));
    MAPSQL_RETURN_IF_ERROR(database.CreateTable(std::move(schema), std::move(layout)).GetStatus());
    return StatementResult{{}, {}, "CREATE TABLE"};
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
    return StatementResult{{}, {}, "DROP TABLE"};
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
    return StatementResult{{}, {}, "ALTER TABLE"};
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
        for (const Table *table : database.Tables())
        {
            result.rows.push_back({table->Name(),
                                   std::string(LayoutKindName(table->GetLayout().kind)),
                                   std::to_string(table->RowCount())});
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
    for (const ColumnSchema &column : table->Columns())
    {
        result.rows.push_back({column.name, column.type.ToString(), column.not_null ? "no" : "yes",
                               column.default_sql.value_or("")});
    }
    return result;
}

} // namespace

Result<StatementResult> Session::Execute(const SyntaxNode *statement)
{
    Result<StatementResult> result = [&]() -> Result<StatementResult>
    {
        switch (statement->Kind())
        {
        case NodeKind::kCreateTableStmt:
            return CreateTable(database_, ast::CreateTableStmt(statement));
        case NodeKind::kDropTableStmt:
            return DropTable(database_, ast::DropTableStmt(statement));
        case NodeKind::kAlterTableStmt:
            return AlterTable(database_, ast::AlterTableStmt(statement));
        case NodeKind::kShowStmt:
            return Show(database_, ast::ShowStmt(statement));
        default:
            return NotSupported(statement);
        }
    }();
    if (result.IsOk() && statement->Kind() != NodeKind::kShowStmt)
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
