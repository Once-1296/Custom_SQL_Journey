#include "engine/session.h"

#include "binder/binder.h"
#include "binder/expression_binder.h"
#include "common/casting.h"
#include "common/source_text.h"
#include "common/sql_text.h"
#include "engine/changes.h"
#include "engine/interpreter.h"
#include "engine/privileges.h"
#include "execution/cast.h"
#include "execution/executor.h"
#include "parser/ast.h"
#include "parser/parser.h"
#include "parser/token.h"
#include "planner/optimizer.h"
#include "storage/file.h"

#include <algorithm>
#include <cctype>
#include <iterator>
#include <set>

namespace mapsql
{
namespace
{

// Columns hold DECIMALs of at most 18 digits; wider ones are only computed (sums and arithmetic
// on them).
Status CheckColumnTypeIsStorable(const LogicalType &type)
{
    if (type.IsWideDecimal())
    {
        return Status(ErrorCode::kTypeError,
                      "a DECIMAL column holds at most 18 digits, not " +
                          std::to_string(type.Precision()) +
                          "; DECIMALs of up to 38 digits are for values a query computes");
    }
    return Status::Ok();
}

// A statement the session can't run where it is: a transaction statement in a block or routine
// (Session::Execute runs the top-level ones), or one only a script runs.
Status NotSupported(const SyntaxNode *statement)
{
    switch (statement->Kind())
    {
    case NodeKind::kBeginStmt:
    case NodeKind::kCommitStmt:
    case NodeKind::kRollbackStmt:
    case NodeKind::kSavepointStmt:
    case NodeKind::kReleaseStmt:
        return Status(ErrorCode::kInvalidArgument, "transaction statements can't be used inside "
                                                   "a block, a function or a procedure");
    default:
        return Status(ErrorCode::kNotSupported, "this statement can't be run here");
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
    const std::string trimmed = std::string(TrimSpace(*text));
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

// ----- Constraints in CREATE TABLE -------------------------------------------------------------

std::optional<std::string> ConstraintNameOf(const SyntaxNode *constraint)
{
    const SyntaxNode *name = constraint->ChildOfKind(NodeKind::kConstraintName);
    if (name == nullptr)
    {
        return std::nullopt;
    }
    const std::optional<ast::Name> value = ast::Name::Cast(name->ChildOfKind(NodeKind::kName));
    return value ? std::optional<std::string>(value->Value()) : std::nullopt;
}

std::vector<std::string> ColumnListOf(const SyntaxNode *node)
{
    std::vector<std::string> names;
    if (const SyntaxNode *list = node->ChildOfKind(NodeKind::kColumnList))
    {
        for (const SyntaxNode *name : list->ChildrenOfKind(NodeKind::kName))
        {
            names.push_back(ast::Name(name).Value());
        }
    }
    return names;
}

// The words of a node's tokens, in capitals: "ON DELETE SET NULL".
std::string WordsOf(const SyntaxNode *node)
{
    std::string words;
    for (const SyntaxElement &child : node->Children())
    {
        if (child.token == nullptr || IsTrivia(child.token->Kind()))
        {
            continue;
        }
        std::string word(child.token->Text());
        std::transform(word.begin(), word.end(), word.begin(), [](char c)
                       { return static_cast<char>(std::toupper(static_cast<unsigned char>(c))); });
        words += (words.empty() ? "" : " ") + word;
    }
    return words;
}

Result<std::vector<std::uint32_t>> Positions(const std::vector<ColumnSchema> &columns,
                                             const std::vector<std::string> &names,
                                             const std::string &table)
{
    std::vector<std::uint32_t> positions;
    for (const std::string &name : names)
    {
        const auto found =
            std::find_if(columns.begin(), columns.end(),
                         [&](const ColumnSchema &column) { return column.name == name; });
        if (found == columns.end())
        {
            return Status(ErrorCode::kNotFound, "the table " + table + " has no column " + name);
        }
        const auto position = static_cast<std::uint32_t>(found - columns.begin());
        if (std::find(positions.begin(), positions.end(), position) != positions.end())
        {
            return Status(ErrorCode::kAlreadyExists, "the column " + name + " is listed twice");
        }
        positions.push_back(position);
    }
    return positions;
}

// A PRIMARY KEY, UNIQUE, CHECK or FOREIGN KEY constraint node, for the table being defined;
// `column` is the column of a column constraint (whose own column list is empty).
Result<ConstraintSchema> ReadConstraint(Database &database, const TableSchema &schema,
                                        const SyntaxNode *node, const std::string *column)
{
    ConstraintSchema constraint;
    std::vector<std::string> names = ColumnListOf(node);
    if (column != nullptr)
    {
        names = {*column};
    }
    switch (node->Kind())
    {
    case NodeKind::kPrimaryKeyConstraint:
        constraint.kind = ConstraintKind::kPrimaryKey;
        break;
    case NodeKind::kUniqueConstraint:
        constraint.kind = ConstraintKind::kUnique;
        break;
    case NodeKind::kCheckConstraint:
    {
        constraint.kind = ConstraintKind::kCheck;
        const std::vector<const SyntaxNode *> parts = node->ChildNodes();
        const auto expression = std::ranges::find_if(parts, [](const SyntaxNode *part)
                                                     { return isa<ast::Expr>(part); });
        if (expression == parts.end())
        {
            return Status(ErrorCode::kSyntaxError, "CHECK needs a condition");
        }
        constraint.check_sql = std::string(TrimSpace((*expression)->Text()));
        if (column == nullptr)
        {
            names.clear();
        }
        break;
    }
    case NodeKind::kForeignKeyConstraint:
    {
        constraint.kind = ConstraintKind::kForeignKey;
        const SyntaxNode *references = node->ChildOfKind(NodeKind::kReferences);
        if (references == nullptr)
        {
            return Status(ErrorCode::kSyntaxError, "FOREIGN KEY needs REFERENCES");
        }
        MAPSQL_ASSIGN_OR_RETURN(
            constraint.references,
            TableName(ast::NameChain::Cast(references->ChildOfKind(NodeKind::kNameChain))));
        // The referenced table: the one being defined, or one that exists.
        const bool self = constraint.references == schema.name;
        const Table *target = self ? nullptr : database.FindTable(constraint.references);
        if (!self && target == nullptr)
        {
            return Status(ErrorCode::kNotFound,
                          "REFERENCES names a table that doesn't exist: " + constraint.references);
        }
        const std::vector<ColumnSchema> &target_columns = self ? schema.columns : target->Columns();
        std::vector<std::string> referenced = ColumnListOf(references);
        if (referenced.empty())
        {
            // Without a column list, the referenced table's primary key.
            const std::vector<ConstraintSchema> *target_constraints =
                self ? nullptr : &target->Constraints();
            if (target_constraints != nullptr)
            {
                for (const ConstraintSchema &other : *target_constraints)
                {
                    if (other.kind == ConstraintKind::kPrimaryKey)
                    {
                        for (const std::uint32_t position : other.columns)
                        {
                            referenced.push_back(target_columns[position].name);
                        }
                    }
                }
            }
            else
            {
                for (const ConstraintSchema &other : schema.constraints)
                {
                    if (other.kind == ConstraintKind::kPrimaryKey)
                    {
                        for (const std::uint32_t position : other.columns)
                        {
                            referenced.push_back(target_columns[position].name);
                        }
                    }
                }
            }
            if (referenced.empty())
            {
                return Status(ErrorCode::kInvalidArgument,
                              "REFERENCES " + constraint.references +
                                  " needs a column list: the table has no PRIMARY KEY");
            }
        }
        MAPSQL_ASSIGN_OR_RETURN(constraint.referenced_columns,
                                Positions(target_columns, referenced, constraint.references));
        for (const SyntaxNode *action : references->ChildrenOfKind(NodeKind::kReferentialAction))
        {
            const std::string words = WordsOf(action);
            ReferentialAction what = ReferentialAction::kNoAction;
            if (words.ends_with("CASCADE"))
            {
                what = ReferentialAction::kCascade;
            }
            else if (words.ends_with("RESTRICT"))
            {
                what = ReferentialAction::kRestrict;
            }
            else if (words.ends_with("SET NULL"))
            {
                what = ReferentialAction::kSetNull;
            }
            else if (words.ends_with("SET DEFAULT"))
            {
                what = ReferentialAction::kSetDefault;
            }
            (words.starts_with("ON DELETE") ? constraint.on_delete : constraint.on_update) = what;
        }
        break;
    }
    default:
        return Status(ErrorCode::kInternal, "not a constraint");
    }
    MAPSQL_ASSIGN_OR_RETURN(constraint.columns, Positions(schema.columns, names, schema.name));
    if (constraint.kind != ConstraintKind::kCheck && constraint.columns.empty())
    {
        return Status(ErrorCode::kSyntaxError,
                      std::string(ConstraintKindName(constraint.kind)) + " needs columns");
    }
    // A name, as PostgreSQL makes them up: orders_pkey, orders_email_key, orders_check,
    // orders_customer_id_fkey.
    if (const std::optional<std::string> name = ConstraintNameOf(node))
    {
        constraint.name = *name;
    }
    else
    {
        std::string base = schema.name;
        if (constraint.kind != ConstraintKind::kPrimaryKey)
        {
            for (const std::uint32_t position : constraint.columns)
            {
                base += "_" + schema.columns[position].name;
            }
        }
        const char *suffix = constraint.kind == ConstraintKind::kPrimaryKey ? "_pkey"
                             : constraint.kind == ConstraintKind::kUnique   ? "_key"
                             : constraint.kind == ConstraintKind::kCheck    ? "_check"
                                                                            : "_fkey";
        constraint.name = base + suffix;
        for (int n = 1; std::ranges::any_of(schema.constraints, [&](const ConstraintSchema &other)
                                            { return other.name == constraint.name; });
             ++n)
        {
            constraint.name = base + suffix + std::to_string(n);
        }
    }
    return constraint;
}

// A column definition's name, type, NULL or NOT NULL and DEFAULT (its other constraints are
// read with the table's).
Result<ColumnSchema> ReadColumn(const ast::ColumnDef &definition)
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
    MAPSQL_RETURN_IF_ERROR(CheckColumnTypeIsStorable(column.type));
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
            column.default_sql = std::string(TrimSpace((*expression)->Text()));
            break;
        }
        default:
            break; // the others, once every column is known
        }
    }
    if (said_null && column.not_null)
    {
        return Status(ErrorCode::kInvalidArgument,
                      "the column " + column.name + " can't be both NULL and NOT NULL");
    }
    return column;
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
    TableSchema schema;
    schema.name = name;
    for (const ast::ColumnDef &definition : statement.Columns())
    {
        MAPSQL_ASSIGN_OR_RETURN(ColumnSchema column, ReadColumn(definition));
        schema.columns.push_back(std::move(column));
    }
    // Constraints: the table's own first (so a column's REFERENCES to this table can find its
    // primary key), then the columns'.
    for (const SyntaxNode *node : statement.Constraints())
    {
        MAPSQL_ASSIGN_OR_RETURN(ConstraintSchema constraint,
                                ReadConstraint(database, schema, node, nullptr));
        schema.constraints.push_back(std::move(constraint));
    }
    for (const ast::ColumnDef &definition : statement.Columns())
    {
        const std::string column = definition.Name()->Value();
        for (const SyntaxNode *node : definition.Constraints())
        {
            switch (node->Kind())
            {
            case NodeKind::kPrimaryKeyConstraint:
            case NodeKind::kUniqueConstraint:
            case NodeKind::kCheckConstraint:
            case NodeKind::kForeignKeyConstraint:
            {
                MAPSQL_ASSIGN_OR_RETURN(ConstraintSchema constraint,
                                        ReadConstraint(database, schema, node, &column));
                schema.constraints.push_back(std::move(constraint));
                break;
            }
            default:
                break;
            }
        }
    }
    std::stable_partition(schema.constraints.begin(), schema.constraints.end(),
                          [](const ConstraintSchema &constraint)
                          { return constraint.kind == ConstraintKind::kPrimaryKey; });
    for (const ConstraintSchema &constraint : schema.constraints)
    {
        if (constraint.kind == ConstraintKind::kCheck)
        {
            MAPSQL_RETURN_IF_ERROR(BindRowExpression(database, schema.name, schema.columns,
                                                     constraint.check_sql, 0, "CHECK")
                                       .GetStatus());
        }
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
            return Status(ErrorCode::kNotFound, database.FindView(name) != nullptr
                                                    ? name + " is a view; use DROP VIEW"
                                                    : "there is no table " + name);
        }
        names.push_back(std::move(name));
    }
    for (const std::string &name : std::set<std::string>(names.begin(), names.end()))
    {
        MAPSQL_RETURN_IF_ERROR(database.DropTable(name));
    }
    return StatementResult{{}, {}, {}, std::nullopt, "DROP TABLE"};
}

// ----- Users ------------------------------------------------------------------------------------

// What a CREATE USER or ALTER USER says: each option at most once.
struct UserOptions
{
    std::optional<std::string> password;
    std::optional<bool> superuser;
};

Result<UserOptions> UserOptionsOf(const SyntaxNode *statement)
{
    UserOptions options;
    const SyntaxNode *list = statement->ChildOfKind(NodeKind::kUserOptions);
    if (list == nullptr)
    {
        return options;
    }
    for (const SyntaxNode *option : list->ChildNodes())
    {
        switch (option->Kind())
        {
        case NodeKind::kPasswordOption:
        {
            if (options.password)
            {
                return Status(ErrorCode::kSyntaxError, "`PASSWORD` is given twice")
                    .WithSpan(option->Span());
            }
            const SyntaxToken *text = option->TokenOfKind(TokenKind::kString);
            if (text == nullptr)
            {
                return Status(ErrorCode::kSyntaxError, "a password is missing");
            }
            options.password = UnquoteString(text->Text());
            break;
        }
        case NodeKind::kSuperuserOption:
        {
            if (options.superuser)
            {
                return Status(ErrorCode::kSyntaxError,
                              "`SUPERUSER` or `NOSUPERUSER` is given twice")
                    .WithSpan(option->Span());
            }
            const SyntaxToken *word = option->FirstChildToken();
            options.superuser = word != nullptr && EqualsIgnoringCase(word->Text(), "superuser");
            break;
        }
        default:
            break;
        }
    }
    return options;
}

// Whether the session's user may manage users: a superuser, or a session in this process.
bool ActsAsSuperuser(const Database &database, const std::optional<std::string> &current)
{
    if (!current)
    {
        return true;
    }
    const UserSchema *user = database.FindUser(*current);
    return user != nullptr && user->superuser;
}

Status NotSuperuser(std::string what)
{
    return Status(ErrorCode::kPermissionDenied, "only a superuser can " + std::move(what));
}

// CREATE USER and ALTER USER: a user with SCRAM credentials for the password (or none, so they
// can't log in yet). ALTER USER changes only what it names.
Result<StatementResult> ChangeUser(Database &database, const std::optional<std::string> &current,
                                   const SyntaxNode *statement, bool create)
{
    const std::optional<ast::Name> name = ast::Name::Cast(statement->ChildOfKind(NodeKind::kName));
    if (!name)
    {
        return Status(ErrorCode::kSyntaxError, "a user name is missing");
    }
    MAPSQL_ASSIGN_OR_RETURN(const UserOptions options, UserOptionsOf(statement));
    // Permissions come first, so the answers don't tell a non-superuser which users exist.
    const bool superuser = ActsAsSuperuser(database, current);
    if (!superuser)
    {
        if (create)
        {
            return NotSuperuser("create users");
        }
        if (name->Value() != *current)
        {
            return NotSuperuser("change another user");
        }
        if (options.superuser)
        {
            return NotSuperuser("make or unmake superusers");
        }
    }
    const UserSchema *existing = database.FindUser(name->Value());
    if (create && existing != nullptr && statement->ChildOfKind(NodeKind::kIfNotExists) != nullptr)
    {
        return StatementResult{{},
                               {},
                               {},
                               std::nullopt,
                               "the user " + name->Value() + " already exists; nothing to do"};
    }
    if (!create && existing == nullptr)
    {
        return Status(ErrorCode::kNotFound, "there is no user " + name->Value());
    }
    UserSchema user = !create ? *existing : UserSchema{name->Value()};
    if (options.password)
    {
        if (options.password->empty())
        {
            return Status(ErrorCode::kInvalidArgument, "a password can't be empty");
        }
        MAPSQL_ASSIGN_OR_RETURN(
            user.credentials,
            MakeScramCredentials(*options.password, database.PasswordIterations()));
    }
    if (options.superuser)
    {
        user.superuser = *options.superuser;
    }
    if (create)
    {
        MAPSQL_RETURN_IF_ERROR(database.CreateUser(std::move(user)));
        return StatementResult{{}, {}, {}, std::nullopt, "CREATE USER"};
    }
    MAPSQL_RETURN_IF_ERROR(database.ReplaceUser(std::move(user)));
    return StatementResult{{}, {}, {}, std::nullopt, "ALTER USER"};
}

Result<StatementResult> DropUser(Database &database, const std::optional<std::string> &current,
                                 const SyntaxNode *statement)
{
    const std::optional<ast::Name> name = ast::Name::Cast(statement->ChildOfKind(NodeKind::kName));
    if (!name)
    {
        return Status(ErrorCode::kSyntaxError, "a user name is missing");
    }
    if (!ActsAsSuperuser(database, current))
    {
        return NotSuperuser("drop users");
    }
    if (database.FindUser(name->Value()) == nullptr &&
        statement->ChildOfKind(NodeKind::kIfExists) != nullptr)
    {
        return StatementResult{{},
                               {},
                               {},
                               std::nullopt,
                               "the user " + name->Value() + " doesn't exist; nothing to do"};
    }
    MAPSQL_RETURN_IF_ERROR(database.DropUser(name->Value()));
    return StatementResult{{}, {}, {}, std::nullopt, "DROP USER"};
}

// The value of a column's DEFAULT (or NULL), for filling a column ALTER TABLE adds.
Result<Value> DefaultValue(const ColumnSchema &column)
{
    if (!column.default_sql)
    {
        return Value::Null(column.type);
    }
    MAPSQL_ASSIGN_OR_RETURN(const SyntaxTree tree, ParseExpression(*column.default_sql));
    for (const SyntaxNode *child : tree.Root()->ChildNodes())
    {
        if (ast::Expr::classof(child))
        {
            ExpressionBinder binder;
            binder.ForbidAggregates("DEFAULT");
            Result<ExprPtr> bound = binder.Bind(ast::Expr(child));
            if (!bound.IsOk())
            {
                return Status(bound.GetStatus().Code(), "DEFAULT " + *column.default_sql + ": " +
                                                            bound.GetStatus().Message());
            }
            ExecutionContext context;
            MAPSQL_ASSIGN_OR_RETURN(const Value value, EvaluateConstant(**bound, context));
            if (!value.IsNull() && !CanCast(value.Type(), column.type))
            {
                return Status(ErrorCode::kTypeError,
                              "DEFAULT " + *column.default_sql + " is " + value.Type().ToString() +
                                  ", which the column " + column.name + " (" +
                                  column.type.ToString() + ") can't take");
            }
            return CastValue(value, column.type);
        }
    }
    return Status(ErrorCode::kSyntaxError, "DEFAULT needs a value");
}

// Checks every row of a table against its constraints, by updating each row to itself.
Status CheckExistingRows(Database &database, Table &table)
{
    std::vector<RowId> ids;
    std::vector<std::vector<Value>> rows;
    MAPSQL_RETURN_IF_ERROR(table.Scan(
        [&](RowId id, std::span<const Value> row)
        {
            ids.push_back(id);
            rows.emplace_back(row.begin(), row.end());
            return Status::Ok();
        }));
    ChangeApplier applier(database);
    return applier.Apply(PlanKind::kUpdate, table, ids, rows);
}

std::vector<ColumnSource> Unchanged(std::size_t count)
{
    std::vector<ColumnSource> sources;
    for (std::uint32_t i = 0; i < count; ++i)
    {
        sources.push_back({i, {}});
    }
    return sources;
}

// The columns a CHECK constraint uses.
Result<std::vector<std::uint32_t>> CheckColumns(Database &database, const Table &table,
                                                const ConstraintSchema &check)
{
    MAPSQL_ASSIGN_OR_RETURN(
        ExprPtr condition,
        BindRowExpression(database, table.Name(), table.Columns(), check.check_sql, 0, "CHECK"));
    std::vector<ColumnBinding> bindings;
    CollectBindings(*condition, bindings);
    std::vector<std::uint32_t> columns;
    for (const ColumnBinding &binding : bindings)
    {
        columns.push_back(binding.column);
    }
    return columns;
}

// The first constraint of the table that uses the column, if any.
Result<const ConstraintSchema *> ConstraintUsing(Database &database, const Table &table,
                                                 std::uint32_t column, bool checks_too)
{
    for (const ConstraintSchema &constraint : table.Constraints())
    {
        std::vector<std::uint32_t> columns = constraint.columns;
        if (constraint.kind == ConstraintKind::kCheck)
        {
            if (!checks_too)
            {
                continue;
            }
            MAPSQL_ASSIGN_OR_RETURN(columns, CheckColumns(database, table, constraint));
        }
        if (std::find(columns.begin(), columns.end(), column) != columns.end())
        {
            return &constraint;
        }
    }
    return static_cast<const ConstraintSchema *>(nullptr);
}

Result<std::uint32_t> ColumnOf(const Table &table, const SyntaxNode *action, std::size_t nth = 0)
{
    const std::vector<const SyntaxNode *> names = action->ChildrenOfKind(NodeKind::kName);
    if (names.size() <= nth)
    {
        return Status(ErrorCode::kSyntaxError, "a column name is missing");
    }
    const std::string name = ast::Name(names[nth]).Value();
    const std::optional<std::uint32_t> column = table.FindColumn(name);
    if (!column)
    {
        return Status(ErrorCode::kNotFound, "the table " + table.Name() + " has no column " + name);
    }
    return *column;
}

Result<StatementResult> AlterTable(Database &database, const ast::AlterTableStmt &statement)
{
    MAPSQL_ASSIGN_OR_RETURN(const std::string name, TableName(statement.Table()));
    Table *table = database.FindTable(name);
    if (table == nullptr)
    {
        return Status(ErrorCode::kNotFound, "there is no table " + name);
    }
    const SyntaxNode *action = statement.Action();
    if (action == nullptr)
    {
        return Status(ErrorCode::kSyntaxError, "ALTER TABLE needs an action");
    }
    const Database::Converter convert = [](const Value &value, const LogicalType &type)
    { return CastValue(value, type); };
    const StatementResult done{{}, {}, {}, std::nullopt, "ALTER TABLE"};
    std::vector<ColumnSchema> columns = table->Columns();
    std::vector<ConstraintSchema> constraints = table->Constraints();
    switch (action->Kind())
    {
    case NodeKind::kSetLayout:
    {
        const ast::SetLayout set_layout(action);
        MAPSQL_ASSIGN_OR_RETURN(
            Layout layout,
            ResolveLayout(set_layout.LayoutText(), set_layout.BuiltIn(), table->ColumnNames()));
        MAPSQL_RETURN_IF_ERROR(database.ChangeLayout(name, std::move(layout)));
        return done;
    }
    case NodeKind::kAddColumn:
    case NodeKind::kAddConstraint:
    {
        TableSchema schema{name, columns, constraints};
        std::vector<ColumnSource> sources = Unchanged(columns.size());
        if (action->Kind() == NodeKind::kAddColumn)
        {
            const std::optional<ast::ColumnDef> definition =
                ast::ColumnDef::Cast(action->ChildOfKind(NodeKind::kColumnDef));
            if (!definition)
            {
                return Status(ErrorCode::kSyntaxError, "ADD COLUMN needs a column definition");
            }
            MAPSQL_ASSIGN_OR_RETURN(ColumnSchema column, ReadColumn(*definition));
            MAPSQL_ASSIGN_OR_RETURN(Value fill, DefaultValue(column));
            const std::string column_name = column.name;
            schema.columns.push_back(std::move(column));
            sources.push_back({std::nullopt, std::move(fill)});
            for (const SyntaxNode *node : definition->Constraints())
            {
                switch (node->Kind())
                {
                case NodeKind::kPrimaryKeyConstraint:
                case NodeKind::kUniqueConstraint:
                case NodeKind::kCheckConstraint:
                case NodeKind::kForeignKeyConstraint:
                {
                    MAPSQL_ASSIGN_OR_RETURN(ConstraintSchema constraint,
                                            ReadConstraint(database, schema, node, &column_name));
                    schema.constraints.push_back(std::move(constraint));
                    break;
                }
                default:
                    break;
                }
            }
        }
        else
        {
            for (const SyntaxNode *node : action->ChildNodes())
            {
                MAPSQL_ASSIGN_OR_RETURN(ConstraintSchema constraint,
                                        ReadConstraint(database, schema, node, nullptr));
                schema.constraints.push_back(std::move(constraint));
            }
        }
        // The new schema must hold together (RewriteTable checks it like CREATE TABLE), and the
        // existing rows must meet the new constraints; if they don't, the table goes back to how
        // it was.
        for (const ConstraintSchema &constraint : schema.constraints)
        {
            if (constraint.kind == ConstraintKind::kCheck)
            {
                MAPSQL_RETURN_IF_ERROR(BindRowExpression(database, name, schema.columns,
                                                         constraint.check_sql, 0, "CHECK")
                                           .GetStatus());
            }
        }
        MAPSQL_RETURN_IF_ERROR(database.RewriteTable(name, schema.columns, schema.constraints,
                                                     std::move(sources), convert));
        if (Status checked = CheckExistingRows(database, *table); !checked.IsOk())
        {
            std::vector<ColumnSource> back = Unchanged(columns.size());
            static_cast<void>(
                database.RewriteTable(name, columns, constraints, std::move(back), convert));
            return checked;
        }
        return done;
    }
    case NodeKind::kDropColumn:
    {
        MAPSQL_ASSIGN_OR_RETURN(const std::uint32_t column, ColumnOf(*table, action));
        if (columns.size() == 1)
        {
            return Status(ErrorCode::kInvalidArgument,
                          "the column " + columns[column].name +
                              " can't be dropped: a table needs at least one column");
        }
        MAPSQL_ASSIGN_OR_RETURN(const ConstraintSchema *used,
                                ConstraintUsing(database, *table, column, true));
        if (used != nullptr)
        {
            return Status(ErrorCode::kConstraintViolation,
                          "the column " + columns[column].name + " can't be dropped: the " +
                              std::string(ConstraintKindName(used->kind)) + " " + used->name +
                              " uses it");
        }
        std::vector<ColumnSource> sources;
        std::vector<ColumnSchema> kept;
        for (std::uint32_t i = 0; i < columns.size(); ++i)
        {
            if (i != column)
            {
                sources.push_back({i, {}});
                kept.push_back(columns[i]);
            }
        }
        for (ConstraintSchema &constraint : constraints)
        {
            for (std::uint32_t &position : constraint.columns)
            {
                position -= position > column ? 1 : 0;
            }
            if (constraint.kind == ConstraintKind::kForeignKey && constraint.references == name)
            {
                for (std::uint32_t &position : constraint.referenced_columns)
                {
                    position -= position > column ? 1 : 0;
                }
            }
        }
        MAPSQL_RETURN_IF_ERROR(database.RewriteTable(name, std::move(kept), std::move(constraints),
                                                     std::move(sources), convert));
        return done;
    }
    case NodeKind::kRenameColumn:
    {
        MAPSQL_ASSIGN_OR_RETURN(const std::uint32_t column, ColumnOf(*table, action));
        const std::vector<const SyntaxNode *> names = action->ChildrenOfKind(NodeKind::kName);
        if (names.size() < 2)
        {
            return Status(ErrorCode::kSyntaxError, "RENAME COLUMN needs a new name");
        }
        const std::string new_name = ast::Name(names[1]).Value();
        if (table->FindColumn(new_name))
        {
            return Status(ErrorCode::kAlreadyExists,
                          "the table " + name + " already has a column " + new_name);
        }
        // A CHECK names columns in its SQL text, which the rename would break.
        for (const ConstraintSchema &constraint : constraints)
        {
            if (constraint.kind != ConstraintKind::kCheck)
            {
                continue;
            }
            MAPSQL_ASSIGN_OR_RETURN(const std::vector<std::uint32_t> used,
                                    CheckColumns(database, *table, constraint));
            if (std::find(used.begin(), used.end(), column) != used.end())
            {
                return Status(ErrorCode::kNotSupported, "the column " + columns[column].name +
                                                            " can't be renamed: the CHECK " +
                                                            constraint.name + " uses it");
            }
        }
        columns[column].name = new_name;
        MAPSQL_RETURN_IF_ERROR(database.RewriteTable(name, std::move(columns),
                                                     std::move(constraints),
                                                     Unchanged(table->Columns().size()), convert));
        return done;
    }
    case NodeKind::kRenameTable:
    {
        const std::optional<ast::Name> new_name =
            ast::Name::Cast(action->ChildOfKind(NodeKind::kName));
        if (!new_name)
        {
            return Status(ErrorCode::kSyntaxError, "RENAME TO needs a name");
        }
        MAPSQL_RETURN_IF_ERROR(database.RenameTable(name, new_name->Value()));
        return done;
    }
    case NodeKind::kAlterColumn:
    {
        MAPSQL_ASSIGN_OR_RETURN(const std::uint32_t column, ColumnOf(*table, action));
        const std::string words = WordsOf(action);
        ColumnSchema &changed = columns[column];
        if (words.ends_with("SET NOT NULL"))
        {
            changed.not_null = true;
        }
        else if (words.ends_with("DROP NOT NULL"))
        {
            for (const ConstraintSchema &constraint : constraints)
            {
                if (constraint.kind == ConstraintKind::kPrimaryKey &&
                    std::find(constraint.columns.begin(), constraint.columns.end(), column) !=
                        constraint.columns.end())
                {
                    return Status(ErrorCode::kConstraintViolation,
                                  "the column " + changed.name +
                                      " is part of the PRIMARY KEY, so it stays NOT NULL");
                }
            }
            changed.not_null = false;
        }
        else if (words.ends_with("DROP DEFAULT"))
        {
            changed.default_sql.reset();
        }
        else if (words.ends_with("SET DEFAULT"))
        {
            const std::vector<const SyntaxNode *> parts = action->ChildNodes();
            const auto expression = std::ranges::find_if(parts, [](const SyntaxNode *node)
                                                         { return isa<ast::Expr>(node); });
            if (expression == parts.end())
            {
                return Status(ErrorCode::kSyntaxError, "SET DEFAULT needs a value");
            }
            changed.default_sql = std::string(TrimSpace((*expression)->Text()));
            MAPSQL_RETURN_IF_ERROR(DefaultValue(changed).GetStatus());
        }
        else if (const std::optional<ast::TypeName> type =
                     ast::TypeName::Cast(action->ChildOfKind(NodeKind::kTypeName)))
        {
            MAPSQL_ASSIGN_OR_RETURN(const ConstraintSchema *used,
                                    ConstraintUsing(database, *table, column, false));
            if (used != nullptr || !database.ReferencingTables(*table).empty())
            {
                for (const Table *other : database.ReferencingTables(*table))
                {
                    for (const ConstraintSchema &constraint : other->Constraints())
                    {
                        if (constraint.references == name &&
                            std::find(constraint.referenced_columns.begin(),
                                      constraint.referenced_columns.end(),
                                      column) != constraint.referenced_columns.end())
                        {
                            used = &constraint;
                        }
                    }
                }
            }
            if (used != nullptr)
            {
                return Status(ErrorCode::kNotSupported,
                              "the type of " + changed.name + " can't change: the " +
                                  std::string(ConstraintKindName(used->kind)) + " " + used->name +
                                  " uses it");
            }
            const std::optional<ast::Name> base = type->BaseName();
            if (!base)
            {
                return Status(ErrorCode::kSyntaxError, "TYPE needs a type");
            }
            const std::string written =
                base->IsQuoted() ? base->Value() : std::string(base->Syntax()->Text());
            MAPSQL_ASSIGN_OR_RETURN(const LogicalType new_type,
                                    LogicalType::FromSql(written, type->Arguments()));
            MAPSQL_RETURN_IF_ERROR(CheckColumnTypeIsStorable(new_type));
            if (!CanCast(changed.type, new_type))
            {
                return Status(ErrorCode::kTypeError,
                              "the column " + changed.name + " can't change from " +
                                  changed.type.ToString() + " to " + new_type.ToString());
            }
            changed.type = new_type;
        }
        else
        {
            return Status(ErrorCode::kSyntaxError, "ALTER COLUMN needs an action");
        }
        MAPSQL_RETURN_IF_ERROR(database.RewriteTable(name, std::move(columns),
                                                     std::move(constraints),
                                                     Unchanged(table->Columns().size()), convert));
        return done;
    }
    default:
        return Status(ErrorCode::kSyntaxError, "ALTER TABLE needs an action");
    }
}

Result<StatementResult> CreateView(Database &database, const SyntaxNode *statement)
{
    MAPSQL_ASSIGN_OR_RETURN(
        const std::string name,
        TableName(ast::NameChain::Cast(statement->ChildOfKind(NodeKind::kNameChain))));
    const std::optional<ast::Query> query =
        ast::Query::Cast(statement->ChildOfKind(NodeKind::kQuery));
    if (!query)
    {
        return Status(ErrorCode::kSyntaxError, "CREATE VIEW needs a query");
    }
    const bool replace = statement->ChildOfKind(NodeKind::kOrReplace) != nullptr;
    const bool if_not_exists = statement->ChildOfKind(NodeKind::kIfNotExists) != nullptr;
    if (database.FindView(name) != nullptr && !replace)
    {
        if (if_not_exists)
        {
            return StatementResult{
                {}, {}, {}, std::nullopt, "the view " + name + " already exists; nothing to do"};
        }
        return Status(ErrorCode::kAlreadyExists, "the view " + name + " already exists");
    }
    // Binding the query checks it and gives its columns.
    Binder binder(database);
    MAPSQL_ASSIGN_OR_RETURN(const BoundQuery bound, binder.BindQuery(*query));
    ViewSchema view{name, ColumnListOf(statement), std::string(TrimSpace(query->Text()))};
    if (!view.columns.empty() && view.columns.size() != bound.names.size())
    {
        return Status(ErrorCode::kTypeError,
                      "the view " + name + " names " + std::to_string(view.columns.size()) +
                          " columns, but its query returns " + std::to_string(bound.names.size()));
    }
    std::set<std::string> names;
    for (const std::string &column : view.columns.empty() ? bound.names : view.columns)
    {
        if (!names.insert(column).second)
        {
            return Status(ErrorCode::kAlreadyExists,
                          "the view " + name + " would have two columns named " + column +
                              "; name them with a column list or aliases");
        }
    }
    if (database.FindView(name) != nullptr)
    {
        MAPSQL_RETURN_IF_ERROR(database.DropView(name));
    }
    MAPSQL_RETURN_IF_ERROR(database.CreateView(std::move(view)));
    return StatementResult{{}, {}, {}, std::nullopt, "CREATE VIEW"};
}

Result<StatementResult> DropView(Database &database, const SyntaxNode *statement)
{
    const bool if_exists = statement->ChildOfKind(NodeKind::kIfExists) != nullptr;
    std::vector<std::string> names;
    for (const SyntaxNode *chain : statement->ChildrenOfKind(NodeKind::kNameChain))
    {
        MAPSQL_ASSIGN_OR_RETURN(std::string name, TableName(ast::NameChain::Cast(chain)));
        if (database.FindView(name) == nullptr)
        {
            if (if_exists)
            {
                continue;
            }
            return Status(ErrorCode::kNotFound, database.FindTable(name) != nullptr
                                                    ? name + " is a table; use DROP TABLE"
                                                    : "there is no view " + name);
        }
        names.push_back(std::move(name));
    }
    for (const std::string &name : std::set<std::string>(names.begin(), names.end()))
    {
        MAPSQL_RETURN_IF_ERROR(database.DropView(name));
    }
    return StatementResult{{}, {}, {}, std::nullopt, "DROP VIEW"};
}

// ----- Indexes
// ------------------------------------------------------------------------------------

Result<StatementResult> CreateIndex(Database &database, const SyntaxNode *statement)
{
    const std::optional<ast::Name> name = ast::Name::Cast(statement->ChildOfKind(NodeKind::kName));
    MAPSQL_ASSIGN_OR_RETURN(
        const std::string table_name,
        TableName(ast::NameChain::Cast(statement->ChildOfKind(NodeKind::kNameChain))));
    if (!name)
    {
        return Status(ErrorCode::kSyntaxError, "an index name is missing");
    }
    const Table *table = database.FindTable(table_name);
    if (table == nullptr)
    {
        return Status(ErrorCode::kNotFound, "there is no table " + table_name);
    }
    IndexSchema index{name->Value()};
    if (database.FindIndex(index.name).second != nullptr &&
        statement->ChildOfKind(NodeKind::kIfNotExists) != nullptr)
    {
        return StatementResult{
            {}, {}, {}, std::nullopt, "the index " + index.name + " already exists; nothing to do"};
    }
    index.unique = statement->TokenOfKind(TokenKind::kKwUnique) != nullptr;
    // USING kind: the name after USING, which is the second name child (the first is the
    // index's own).
    const std::vector<const SyntaxNode *> names = statement->ChildrenOfKind(NodeKind::kName);
    if (names.size() > 1)
    {
        const std::string kind = ast::Name(names[1]).Value();
        const std::optional<IndexKind> found = IndexKindFromName(kind);
        if (!found)
        {
            return Status(ErrorCode::kInvalidArgument,
                          kind + " is not an index kind; use btree, hash or zonemap")
                .WithSpan(names[1]->Span());
        }
        index.kind = *found;
    }
    for (const SyntaxNode *column : statement->ChildrenOfKind(NodeKind::kIndexColumn))
    {
        const std::optional<ast::Name> column_name =
            ast::Name::Cast(column->ChildOfKind(NodeKind::kName));
        if (!column_name)
        {
            return Status(ErrorCode::kSyntaxError, "a column name is missing");
        }
        const std::optional<std::uint32_t> position = table->FindColumn(column_name->Value());
        if (!position)
        {
            return Status(ErrorCode::kNotFound,
                          "the table " + table_name + " has no column " + column_name->Value())
                .WithSpan(column->Span());
        }
        index.columns.push_back(*position);
        index.descending.push_back(column->TokenOfKind(TokenKind::kKwDesc) != nullptr);
    }
    MAPSQL_RETURN_IF_ERROR(database.CreateIndex(table_name, std::move(index)));
    return StatementResult{{}, {}, {}, std::nullopt, "CREATE INDEX"};
}

Result<StatementResult> DropIndex(Database &database, const SyntaxNode *statement)
{
    const std::optional<ast::Name> name = ast::Name::Cast(statement->ChildOfKind(NodeKind::kName));
    if (!name)
    {
        return Status(ErrorCode::kSyntaxError, "an index name is missing");
    }
    if (database.FindIndex(name->Value()).second == nullptr &&
        statement->ChildOfKind(NodeKind::kIfExists) != nullptr)
    {
        return StatementResult{{},
                               {},
                               {},
                               std::nullopt,
                               "the index " + name->Value() + " doesn't exist; nothing to do"};
    }
    MAPSQL_RETURN_IF_ERROR(database.DropIndex(name->Value()));
    return StatementResult{{}, {}, {}, std::nullopt, "DROP INDEX"};
}

// SHOW INDEXES [FROM t]: one row per index, by table and then as the table keeps them.
StatementResult ShowIndexes(const Database &database, const Table *only)
{
    StatementResult result;
    result.columns = {"name", "table", "kind", "unique", "columns", "constraint"};
    result.types = {LogicalType::Text(),    LogicalType::Text(), LogicalType::Text(),
                    LogicalType::Boolean(), LogicalType::Text(), LogicalType::Text()};
    for (const Table *table : database.Tables())
    {
        if (only != nullptr && table != only)
        {
            continue;
        }
        for (const std::unique_ptr<TableIndex> &index : table->Indexes())
        {
            const IndexSchema &schema = index->Schema();
            std::string columns;
            for (std::size_t i = 0; i < schema.columns.size(); ++i)
            {
                columns += (i > 0 ? ", " : "") + table->Columns()[schema.columns[i]].name +
                           (i < schema.descending.size() && schema.descending[i] ? " DESC" : "");
            }
            result.rows.push_back({Value::Text(schema.name), Value::Text(table->Name()),
                                   Value::Text(std::string(IndexKindName(schema.kind))),
                                   Value::Boolean(schema.unique), Value::Text(columns),
                                   schema.constraint.empty() ? Value::Null(LogicalType::Text())
                                                             : Value::Text(schema.constraint)});
        }
    }
    return result;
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
    if (*what == ast::ShowStmt::What::kIndexes && !statement.Table())
    {
        return ShowIndexes(database, nullptr);
    }
    MAPSQL_ASSIGN_OR_RETURN(const std::string name, TableName(statement.Table()));
    const Table *table = database.FindTable(name);
    if (table == nullptr)
    {
        return Status(ErrorCode::kNotFound, "there is no table " + name);
    }
    if (*what == ast::ShowStmt::What::kIndexes)
    {
        return ShowIndexes(database, table);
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
Result<BoundQuery> BindPlanned(Database &database, const SyntaxNode *statement,
                               const ScriptNames *names)
{
    Binder binder(database, names);
    switch (statement->Kind())
    {
    case NodeKind::kQuery:
        return binder.BindQuery(ast::Query(statement));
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

// What a statement's run needs besides its plan: the context its expressions run in and how its
// changes are applied. A kept plan keeps one, with operators built once.
struct PlanRun
{
    PlanRun(Database &database, const FunctionCaller &call)
        : context(&database, ExecutorPlanRunner()), applier(database),
          changes([this](PlanKind kind, Table &table, std::span<const RowId> ids,
                         std::span<const std::vector<Value>> rows,
                         std::span<const std::uint32_t> written)
                  { return applier.Apply(kind, table, ids, rows, written); })
    {
        context.SetFunctionCaller(call);
    }
    PlanRun(const PlanRun &) = delete;
    PlanRun &operator=(const PlanRun &) = delete;

    ExecutionContext context;
    ChangeApplier applier;
    ChangeHandler changes;
    std::unique_ptr<PhysicalOperator> root; // built once, when every operator is Reusable()
    DataChunk batch;                        // root's batches, its memory kept between runs
};

// Runs a bound, optimized plan with `run`'s context (and its operators, if it has them).
// `parameters` are a kept plan's values for this run.
Result<StatementResult> RunWith(PlanRun &run, const SyntaxNode *statement, const BoundQuery &bound,
                                const LogicalPlan &plan, const std::vector<Value> *parameters,
                                std::span<const std::vector<Value>> rows = {})
{
    if (parameters != nullptr)
    {
        run.context.SetParameters(*parameters);
    }
    // A batch's rows, for the plan's VALUES; forgotten after the run.
    run.context.SetParameterRows(rows);
    struct Forget
    {
        ExecutionContext &context;
        ~Forget() { context.SetParameterRows({}); }
    } forget{run.context};
    StatementResult result;
    std::uint64_t count = 0;
    // What the consumer fills, behind one pointer: a lambda that small is kept inside the
    // std::function, not allocated for every run.
    struct Collected
    {
        StatementResult &result;
        std::uint64_t &count;
        bool rows;
    } collected{result, count, bound.returns_rows};
    const BatchConsumer consume = [into = &collected](const DataChunk &batch) -> Result<bool>
    {
        into->count += batch.size;
        if (into->rows)
        {
            for (std::size_t row = 0; row < batch.size; ++row)
            {
                into->result.rows.push_back(batch.Row(row));
            }
        }
        return true;
    };
    if (run.root != nullptr)
    {
        MAPSQL_RETURN_IF_ERROR(RunOperators(*run.root, consume, run.batch));
    }
    else
    {
        MAPSQL_RETURN_IF_ERROR(
            RunPlan(plan, run.context, consume, &run.changes, !bound.returns_rows));
    }
    if (bound.returns_rows)
    {
        result.columns = bound.names;
        result.types = plan.Types();
    }
    if (statement->Kind() != NodeKind::kQueryStmt && statement->Kind() != NodeKind::kQuery)
    {
        result.changed = count;
        result.text = std::string(ChangeWord(statement->Kind())) + " " + std::to_string(count);
    }
    return result;
}

Result<StatementResult> RunBound(Database &database, const SyntaxNode *statement,
                                 const BoundQuery &bound, const LogicalPlan &plan,
                                 const FunctionCaller &call)
{
    PlanRun run(database, call);
    return RunWith(run, statement, bound, plan, nullptr);
}

Result<StatementResult> RunPlanned(Database &database, const SyntaxNode *statement,
                                   const ScriptNames *names, const FunctionCaller &call,
                                   const OptimizeOptions &options)
{
    MAPSQL_ASSIGN_OR_RETURN(BoundQuery bound, BindPlanned(database, statement, names));
    MAPSQL_RETURN_IF_ERROR(CheckPrivileges(database, bound));
    bound.plan = Optimize(std::move(bound.plan), options);
    return RunBound(database, statement, bound, *bound.plan, call);
}

// A statement's script names, binding its parameters as BoundParameters for a kept plan, and
// noting when binding needed a parameter's value instead.
class SlotNames final : public ScriptNames
{
public:
    SlotNames(const ScriptNames &names, const StatementParameters &parameters)
        : names_(names), parameters_(parameters)
    {
    }

    const Value *Variable(std::string_view name) const override { return names_.Variable(name); }
    bool IsRow(std::string_view name) const override { return names_.IsRow(name); }
    const Value *Field(std::string_view row, std::string_view field) const override
    {
        return names_.Field(row, field);
    }
    const Status *CaughtError() const override { return names_.CaughtError(); }
    const RoutineSchema *Function(std::string_view name) const override
    {
        return names_.Function(name);
    }
    const Value *Parameter(std::uint32_t offset) const override { return names_.Parameter(offset); }
    std::optional<std::uint32_t> ParameterSlot(std::uint32_t offset) const override
    {
        const auto found = parameters_.number_at.find(offset);
        if (found == parameters_.number_at.end())
        {
            return std::nullopt;
        }
        return found->second - 1;
    }
    void NoteParameterValueUsed() const override { value_used_ = true; }

    bool ValueUsed() const noexcept { return value_used_; }

private:
    const ScriptNames &names_;
    const StatementParameters &parameters_;
    mutable bool value_used_ = false;
};

// EXPLAIN: the optimized plan, one row per node, indented by depth.
Result<StatementResult> Explain(Database &database, const ast::ExplainStmt &explain,
                                const ScriptNames *names, const OptimizeOptions &options)
{
    const SyntaxNode *statement = explain.Statement();
    if (statement == nullptr)
    {
        return Status(ErrorCode::kSyntaxError, "EXPLAIN needs a statement");
    }
    MAPSQL_ASSIGN_OR_RETURN(BoundQuery bound, BindPlanned(database, statement, names));
    MAPSQL_RETURN_IF_ERROR(CheckPrivileges(database, bound));
    bound.plan = Optimize(std::move(bound.plan), options);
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

// ----- Access control (Part 10) ---------------------------------------------------------------

Status Require(const Database &database, std::string_view object, Privilege privilege,
               std::string what)
{
    if (!database.Allowed(database.User(), object, privilege))
    {
        return PermissionDenied(database.User(), what);
    }
    return Status::Ok();
}

// The names in a node's name-chain children (tables), each one part.
Result<std::vector<std::string>> ChainNames(const SyntaxNode *node)
{
    std::vector<std::string> names;
    if (node == nullptr)
    {
        return names;
    }
    for (const SyntaxNode *chain : node->ChildrenOfKind(NodeKind::kNameChain))
    {
        MAPSQL_ASSIGN_OR_RETURN(std::string name, TableName(ast::NameChain::Cast(chain)));
        names.push_back(std::move(name));
    }
    return names;
}

// What a definition needs before it runs (DML and queries are checked when bound).
Status CheckDefinition(const Database &database, const SyntaxNode *statement)
{
    if (database.IsSuperuser(database.User()))
    {
        return Status::Ok();
    }
    switch (statement->Kind())
    {
    case NodeKind::kCreateTableStmt:
        return Require(database, "", Privilege::kCreate, "CREATE in this database");
    case NodeKind::kCreateViewStmt:
    {
        MAPSQL_RETURN_IF_ERROR(
            Require(database, "", Privilege::kCreate, "CREATE in this database"));
        // OR REPLACE drops the old view: that needs DROP on it.
        MAPSQL_ASSIGN_OR_RETURN(const std::vector<std::string> names, ChainNames(statement));
        for (const std::string &name : names)
        {
            if (statement->ChildOfKind(NodeKind::kOrReplace) != nullptr &&
                database.FindView(name) != nullptr)
            {
                MAPSQL_RETURN_IF_ERROR(Require(database, name, Privilege::kDrop, "DROP " + name));
            }
        }
        return Status::Ok();
    }
    case NodeKind::kDropTableStmt:
    case NodeKind::kDropViewStmt:
    {
        MAPSQL_ASSIGN_OR_RETURN(const std::vector<std::string> names, ChainNames(statement));
        for (const std::string &name : names)
        {
            MAPSQL_RETURN_IF_ERROR(Require(database, name, Privilege::kDrop, "DROP " + name));
        }
        return Status::Ok();
    }
    case NodeKind::kAlterTableStmt:
    case NodeKind::kCreateIndexStmt:
    case NodeKind::kTruncateStmt:
    {
        MAPSQL_ASSIGN_OR_RETURN(const std::vector<std::string> names, ChainNames(statement));
        const bool truncate = statement->Kind() == NodeKind::kTruncateStmt;
        for (const std::string &name : names)
        {
            MAPSQL_RETURN_IF_ERROR(Require(database, name,
                                           truncate ? Privilege::kTruncate : Privilege::kAlter,
                                           (truncate ? "TRUNCATE " : "ALTER ") + name));
        }
        return Status::Ok();
    }
    case NodeKind::kDropIndexStmt:
    {
        const std::optional<ast::Name> name =
            ast::Name::Cast(statement->ChildOfKind(NodeKind::kName));
        if (name)
        {
            if (const Table *table = database.FindIndex(name->Value()).first; table != nullptr)
            {
                return Require(database, table->Name(), Privilege::kAlter,
                               "ALTER " + table->Name());
            }
        }
        return Status::Ok();
    }
    default:
        return Status::Ok();
    }
}

// The foreign keys a table has.
std::vector<ConstraintSchema> ForeignKeysOf(const Database &database, const std::string &name)
{
    std::vector<ConstraintSchema> keys;
    if (const Table *table = database.FindTable(name); table != nullptr)
    {
        for (const ConstraintSchema &constraint : table->Constraints())
        {
            if (constraint.kind == ConstraintKind::kForeignKey)
            {
                keys.push_back(constraint);
            }
        }
    }
    return keys;
}

// A foreign key that CREATE or ALTER TABLE added needs REFERENCES on the columns it refers to
// (checked afterwards, when the statement has worked them out; a failure undoes it).
Status CheckNewReferences(const Database &database, const std::string &table,
                          const std::vector<ConstraintSchema> &before)
{
    for (const ConstraintSchema &key : ForeignKeysOf(database, table))
    {
        const Table *referenced = database.FindTable(key.references);
        if (referenced == nullptr || key.references == table ||
            std::find(before.begin(), before.end(), key) != before.end())
        {
            continue;
        }
        for (const std::uint32_t column : key.referenced_columns)
        {
            const std::string &name = referenced->Columns()[column].name;
            if (!database.Allowed(database.User(), key.references, Privilege::kReferences, name))
            {
                return PermissionDenied(database.User(),
                                        "REFERENCE the column " + name + " of " + key.references);
            }
        }
    }
    return Status::Ok();
}

// Whoever makes a table or view owns it.
Status RecordOwner(Database &database, const SyntaxNode *statement, const StatementResult &result)
{
    if (!database.User() || (result.text != "CREATE TABLE" && result.text != "CREATE VIEW"))
    {
        return Status::Ok();
    }
    MAPSQL_ASSIGN_OR_RETURN(const std::vector<std::string> names, ChainNames(statement));
    for (const std::string &name : names)
    {
        MAPSQL_RETURN_IF_ERROR(database.SetOwner(OwnedKind::kTable, name, database.User()));
    }
    return Status::Ok();
}

Result<StatementResult> RoleStatement(Database &database, const SyntaxNode *statement)
{
    const bool create = statement->Kind() == NodeKind::kCreateRoleStmt;
    if (!database.IsSuperuser(database.User()))
    {
        return Status(ErrorCode::kPermissionDenied, std::string("only a superuser can ") +
                                                        (create ? "create" : "drop") + " roles");
    }
    const std::optional<ast::Name> name = ast::Name::Cast(statement->ChildOfKind(NodeKind::kName));
    if (!name)
    {
        return Status(ErrorCode::kSyntaxError, "a role name is missing");
    }
    const std::string role = name->Value();
    if (create)
    {
        if (statement->ChildOfKind(NodeKind::kIfNotExists) != nullptr && database.IsRole(role))
        {
            return StatementResult{
                {}, {}, {}, std::nullopt, "the role " + role + " already exists; nothing to do"};
        }
        MAPSQL_RETURN_IF_ERROR(database.CreateRole(role));
        return StatementResult{{}, {}, {}, std::nullopt, "CREATE ROLE"};
    }
    if (statement->ChildOfKind(NodeKind::kIfExists) != nullptr && !database.IsRole(role))
    {
        return StatementResult{
            {}, {}, {}, std::nullopt, "the role " + role + " doesn't exist; nothing to do"};
    }
    MAPSQL_RETURN_IF_ERROR(database.DropRole(role));
    return StatementResult{{}, {}, {}, std::nullopt, "DROP ROLE"};
}

// One item of a privilege list: a privilege with its columns, or (for role grants) a name.
struct PrivilegeItem
{
    std::optional<Privilege> privilege; // none: ALL
    std::vector<std::string> columns;
    std::string name; // the word as written, when it was a name
};

Result<std::vector<PrivilegeItem>> PrivilegeItems(const SyntaxNode *list)
{
    std::vector<PrivilegeItem> items;
    for (const SyntaxNode *node : list->ChildrenOfKind(NodeKind::kPrivilege))
    {
        PrivilegeItem item;
        std::string word;
        if (const std::optional<ast::Name> name =
                ast::Name::Cast(node->ChildOfKind(NodeKind::kName)))
        {
            item.name = name->Value();
            word = item.name;
        }
        else
        {
            for (const SyntaxElement &child : node->Children())
            {
                if (child.token != nullptr)
                {
                    word = std::string(child.token->Text());
                    break;
                }
            }
        }
        std::transform(word.begin(), word.end(), word.begin(), [](char c)
                       { return static_cast<char>(std::toupper(static_cast<unsigned char>(c))); });
        if (word != "ALL")
        {
            for (int i = 0; i <= static_cast<int>(Privilege::kCreate); ++i)
            {
                if (PrivilegeName(static_cast<Privilege>(i)) == word)
                {
                    item.privilege = static_cast<Privilege>(i);
                }
            }
            if (!item.privilege && item.name.empty())
            {
                return Status(ErrorCode::kSyntaxError, "there is no privilege " + word);
            }
        }
        if (const SyntaxNode *columns = node->ChildOfKind(NodeKind::kColumnList))
        {
            for (const SyntaxNode *column : columns->ChildrenOfKind(NodeKind::kName))
            {
                item.columns.push_back(ast::Name(column).Value());
            }
        }
        items.push_back(std::move(item));
    }
    return items;
}

Result<std::vector<std::string>> Grantees(const SyntaxNode *statement)
{
    std::vector<std::string> names;
    if (const SyntaxNode *list = statement->ChildOfKind(NodeKind::kGranteeList))
    {
        for (const SyntaxNode *name : list->ChildrenOfKind(NodeKind::kName))
        {
            names.push_back(ast::Name(name).Value());
        }
    }
    if (names.empty())
    {
        return Status(ErrorCode::kSyntaxError, "GRANT and REVOKE need a user or role");
    }
    return names;
}

Result<StatementResult> GrantOrRevoke(Database &database, const SyntaxNode *statement)
{
    const bool grant = statement->Kind() == NodeKind::kGrantStmt;
    const char *word = grant ? "GRANT" : "REVOKE";
    const SyntaxNode *list = statement->ChildOfKind(NodeKind::kPrivilegeList);
    if (list == nullptr)
    {
        return Status(ErrorCode::kSyntaxError, std::string(word) + " needs privileges");
    }
    MAPSQL_ASSIGN_OR_RETURN(const std::vector<PrivilegeItem> items, PrivilegeItems(list));
    MAPSQL_ASSIGN_OR_RETURN(const std::vector<std::string> grantees, Grantees(statement));
    const SyntaxNode *objects = statement->ChildOfKind(NodeKind::kObjectList);
    const std::optional<std::string> &user = database.User();
    if (objects == nullptr)
    {
        // Roles: GRANT analyst TO ada.
        if (!database.IsSuperuser(user))
        {
            return Status(ErrorCode::kPermissionDenied, std::string("only a superuser can ") +
                                                            (grant ? "grant" : "revoke") +
                                                            " roles");
        }
        for (const PrivilegeItem &item : items)
        {
            const std::string role = item.name.empty() && item.privilege
                                         ? std::string(PrivilegeName(*item.privilege))
                                         : item.name;
            if (role.empty() || !item.columns.empty())
            {
                return Status(ErrorCode::kSyntaxError,
                              std::string(word) + " of privileges needs ON and what they are on");
            }
            for (const std::string &member : grantees)
            {
                MAPSQL_RETURN_IF_ERROR(grant ? database.GrantRole(role, member)
                                             : database.RevokeRole(role, member));
            }
        }
        return StatementResult{{}, {}, {}, std::nullopt, word};
    }
    MAPSQL_ASSIGN_OR_RETURN(std::vector<std::string> targets, ChainNames(objects));
    const bool on_database = targets.empty();
    if (on_database)
    {
        targets.emplace_back();
    }
    for (const std::string &object : targets)
    {
        const Table *table = on_database ? nullptr : database.FindTable(object);
        if (!on_database && table == nullptr && database.FindView(object) == nullptr)
        {
            return Status(ErrorCode::kNotFound, "there is no table or view " + object);
        }
        // ALL means every privilege the object can have.
        std::vector<PrivilegeItem> expanded;
        for (const PrivilegeItem &item : items)
        {
            if (item.privilege)
            {
                expanded.push_back(item);
                continue;
            }
            if (!item.name.empty() && item.name != "all")
            {
                return Status(ErrorCode::kSyntaxError, "there is no privilege " + item.name);
            }
            for (int i = 0; i <= static_cast<int>(Privilege::kCreate); ++i)
            {
                const auto privilege = static_cast<Privilege>(i);
                if ((privilege == Privilege::kCreate) == on_database)
                {
                    expanded.push_back({privilege, {}, {}});
                }
            }
        }
        for (const PrivilegeItem &item : expanded)
        {
            const Privilege privilege = *item.privilege;
            const std::string name(PrivilegeName(privilege));
            if ((privilege == Privilege::kCreate) != on_database)
            {
                return Status(ErrorCode::kInvalidArgument,
                              on_database ? name + " isn't a privilege on the database"
                                          : "CREATE is a privilege on the database: " +
                                                std::string(word) + " CREATE ON DATABASE");
            }
            if (!item.columns.empty() && !HasColumns(privilege))
            {
                return Status(ErrorCode::kInvalidArgument, name + " can't be limited to columns");
            }
            for (const std::string &column : item.columns)
            {
                if (table == nullptr ? database.FindView(object) != nullptr
                                     : !table->FindColumn(column).has_value())
                {
                    return Status(ErrorCode::kNotFound, object + " has no column " + column);
                }
            }
            // The right to grant: the owner, a superuser, or a grant WITH GRANT OPTION.
            bool may = true;
            if (item.columns.empty())
            {
                may = database.Allowed(user, object, privilege, std::nullopt, true);
            }
            for (const std::string &column : item.columns)
            {
                may = may && database.Allowed(user, object, privilege, column, true);
            }
            if (!may)
            {
                return PermissionDenied(user,
                                        std::string(grant ? "grant " : "revoke ") + name +
                                            (on_database ? " on the database" : " on " + object));
            }
            for (const std::string &grantee : grantees)
            {
                if (grant)
                {
                    MAPSQL_RETURN_IF_ERROR(database.Grant(
                        {grantee, object, privilege, item.columns,
                         statement->ChildOfKind(NodeKind::kGrantOption) != nullptr}));
                }
                else
                {
                    const Status revoked =
                        database.Revoke(grantee, object, privilege, item.columns);
                    // REVOKE ALL takes what there is.
                    if (!revoked.IsOk() &&
                        (revoked.Code() != ErrorCode::kNotFound || items[0].privilege))
                    {
                        return revoked;
                    }
                }
            }
        }
    }
    return StatementResult{{}, {}, {}, std::nullopt, word};
}

// VACUUM [table]: writes every table (or the one named) again in the current record format,
// with its rows, indexes and constraints as they were, and gives the file's unused end back. A
// file MapSQL 2.0 made keeps its tables' wide records until then. Superusers only.
Result<StatementResult> Vacuum(Database &database, const ast::VacuumStmt &statement)
{
    if (!database.IsSuperuser(database.User()))
    {
        return PermissionDenied(database.User(), "VACUUM");
    }
    std::vector<std::string> names;
    if (statement.Table())
    {
        MAPSQL_ASSIGN_OR_RETURN(std::string name, TableName(statement.Table()));
        if (database.FindTable(name) == nullptr)
        {
            return Status(ErrorCode::kNotFound, "there is no table " + name);
        }
        names.push_back(std::move(name));
    }
    else
    {
        for (const Table *table : database.Tables())
        {
            names.push_back(table->Name());
        }
    }
    // While compacting, new pages are the lowest free ones, so a table's copy fills the space
    // its old rows and those of the tables before it leave. Only a copy that had to grow the file
    // ends up past the old end; written once more, it moves into the space freed since, and the
    // free end of the file goes. (A failure rolls the statement back, which ends compacting.)
    Pager &pager = database.GetPager();
    MAPSQL_RETURN_IF_ERROR(pager.BeginCompacting());
    const auto rewrite = [&](const std::string &name) -> Result<bool>
    {
        const std::uint32_t pages = pager.PageCount();
        MAPSQL_RETURN_IF_ERROR(database.ChangeLayout(name, database.FindTable(name)->GetLayout()));
        return pager.PageCount() > pages;
    };
    std::vector<std::string> grew;
    for (const std::string &name : names)
    {
        MAPSQL_ASSIGN_OR_RETURN(const bool grown, rewrite(name));
        if (grown)
        {
            grew.push_back(name);
        }
    }
    for (const std::string &name : grew)
    {
        MAPSQL_RETURN_IF_ERROR(rewrite(name).GetStatus());
    }
    // The catalog's rows changed as the tables moved, maybe on pages past the old end: they move
    // last.
    MAPSQL_RETURN_IF_ERROR(database.RewriteCatalog());
    MAPSQL_RETURN_IF_ERROR(pager.EndCompacting());
    return StatementResult{{}, {}, {}, std::nullopt, "VACUUM " + std::to_string(names.size())};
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

namespace
{

bool TakesParametersOrSubqueries(const BoundExpr &expr)
{
    bool takes = false;
    ForEachExpr(expr,
                [&](const BoundExpr &node)
                {
                    takes = takes || node.Kind() == BoundExprKind::kParameter ||
                            node.Kind() == BoundExprKind::kSubquery;
                });
    return takes;
}

// Whether a plan's parameters are all in one one-row VALUES (INSERT ... VALUES (?, ...)), and
// it has no subqueries: then a batch's rows can be that VALUES' rows, in one run.
bool OnlyValuesTakeParameters(const LogicalPlan &plan, int &values)
{
    if (const auto *rows = dyn_cast<ValuesPlan>(&plan))
    {
        if (rows->Rows().size() != 1)
        {
            return false;
        }
        ++values;
        for (const ExprPtr &expr : rows->Rows()[0].Get())
        {
            bool subquery = false;
            ForEachExpr(*expr, [&](const BoundExpr &node)
                        { subquery = subquery || node.Kind() == BoundExprKind::kSubquery; });
            if (subquery)
            {
                return false;
            }
        }
    }
    else
    {
        for (ExprPtr *slot : const_cast<LogicalPlan &>(plan).Expressions())
        {
            if (TakesParametersOrSubqueries(**slot))
            {
                return false;
            }
        }
    }
    return std::all_of(plan.Children().begin(), plan.Children().end(), [&](const PlanPtr &child)
                       { return OnlyValuesTakeParameters(*child, values); });
}

} // namespace

// What a PlanSlot keeps. Nothing a plan computes from may change between its runs without the
// schema version changing: built-in functions are all deterministic, so folding them once is
// right for every run (a function such as now() would have to stay out of folding).
struct KeptPlan
{
    std::uint64_t schema_version = 0;
    bool use_indexes = true;
    std::vector<LogicalType> parameter_types;
    BoundQuery bound; // as bound: what each run's privilege check walks
    PlanPtr plan;     // optimized: what runs
    std::unique_ptr<PlanRun> run;
    bool batchable = false; // a batch's rows can all go through one run (OnlyValuesTakeParameters)
};

PlanSlot::PlanSlot() = default;
PlanSlot::~PlanSlot() = default;
PlanSlot::PlanSlot(PlanSlot &&) noexcept = default;
PlanSlot &PlanSlot::operator=(PlanSlot &&) noexcept = default;

Session::Session(Database &database)
    : database_(database),
      interpreter_(std::make_unique<Interpreter>(
          database, [this](const SyntaxNode *statement, const ScriptNames *names)
          { return RunSimple(statement, names); }))
{
}

Session::~Session()
{
    if (in_transaction_)
    {
        static_cast<void>(database_.Rollback());
    }
}

Result<StatementResult> Session::RunSimple(const SyntaxNode *statement, const ScriptNames *names)
{
    const FunctionCaller call = [this](std::string_view name, std::span<const Value> arguments)
    { return interpreter_->CallFunction(name, arguments); };
    MAPSQL_RETURN_IF_ERROR(CheckDefinition(database_, statement));
    // The foreign keys a table has before CREATE or ALTER TABLE, to check those it adds.
    std::string defined;
    std::vector<ConstraintSchema> keys_before;
    if ((statement->Kind() == NodeKind::kCreateTableStmt ||
         statement->Kind() == NodeKind::kAlterTableStmt) &&
        !database_.IsSuperuser(database_.User()))
    {
        MAPSQL_ASSIGN_OR_RETURN(const std::vector<std::string> tables, ChainNames(statement));
        if (!tables.empty())
        {
            defined = tables[0];
            keys_before = ForeignKeysOf(database_, defined);
        }
    }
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
        case NodeKind::kQuery:
        case NodeKind::kQueryStmt:
        case NodeKind::kInsertStmt:
        case NodeKind::kUpdateStmt:
        case NodeKind::kDeleteStmt:
            if (kept_slot_ != nullptr && statement == kept_statement_ && names != nullptr &&
                interpreter_->HasNoScriptNames())
            {
                return RunKept(statement, *names);
            }
            return RunPlanned(database_, statement, names, call, OptimizeOptions{use_indexes_});
        case NodeKind::kTruncateStmt:
            return Truncate(database_, ast::TruncateStmt(statement));
        case NodeKind::kVacuumStmt:
            return Vacuum(database_, ast::VacuumStmt(statement));
        case NodeKind::kExplainStmt:
            return Explain(database_, ast::ExplainStmt(statement), names,
                           OptimizeOptions{use_indexes_});
        case NodeKind::kCreateViewStmt:
            return CreateView(database_, statement);
        case NodeKind::kDropViewStmt:
            return DropView(database_, statement);
        case NodeKind::kCreateIndexStmt:
            return CreateIndex(database_, statement);
        case NodeKind::kDropIndexStmt:
            return DropIndex(database_, statement);
        case NodeKind::kCreateUserStmt:
            return ChangeUser(database_, user_, statement, true);
        case NodeKind::kAlterUserStmt:
            return ChangeUser(database_, user_, statement, false);
        case NodeKind::kDropUserStmt:
            return DropUser(database_, user_, statement);
        case NodeKind::kCreateRoleStmt:
        case NodeKind::kDropRoleStmt:
            return RoleStatement(database_, statement);
        case NodeKind::kGrantStmt:
        case NodeKind::kRevokeStmt:
            return GrantOrRevoke(database_, statement);
        default:
            return NotSupported(statement);
        }
    }();
    if (result.IsOk())
    {
        if (!defined.empty())
        {
            MAPSQL_RETURN_IF_ERROR(CheckNewReferences(database_, defined, keys_before));
        }
        MAPSQL_RETURN_IF_ERROR(RecordOwner(database_, statement, *result));
    }
    return result;
}

namespace
{

// A transaction statement's savepoint name, if it has one.
std::optional<std::string> SavepointName(const SyntaxNode *statement)
{
    const std::optional<ast::Name> name = ast::Name::Cast(statement->ChildOfKind(NodeKind::kName));
    if (!name)
    {
        return std::nullopt;
    }
    return name->Value();
}

Status NoTransaction()
{
    return Status(ErrorCode::kInvalidArgument, "there is no transaction in progress");
}

} // namespace

Result<StatementResult> Session::RunTransactionStatement(const SyntaxNode *statement)
{
    const auto done = [](std::string text)
    { return StatementResult{{}, {}, {}, std::nullopt, std::move(text)}; };
    const std::optional<std::string> name = SavepointName(statement);
    // The most recent savepoint with the name.
    const auto find = [&]() -> Result<std::size_t>
    {
        for (std::size_t i = savepoints_.size(); i-- > 0;)
        {
            if (savepoints_[i].name == *name)
            {
                return i;
            }
        }
        return Status(ErrorCode::kNotFound, "there is no savepoint " + *name);
    };
    switch (statement->Kind())
    {
    case NodeKind::kBeginStmt:
        if (in_transaction_)
        {
            return Status(ErrorCode::kInvalidArgument, "a transaction is already in progress");
        }
        MAPSQL_RETURN_IF_ERROR(database_.Begin());
        in_transaction_ = true;
        return done("BEGIN");
    case NodeKind::kCommitStmt:
    {
        if (!in_transaction_)
        {
            return NoTransaction();
        }
        Status committed = database_.Commit();
        if (!committed.IsOk() && database_.InTransaction())
        {
            return committed; // still in progress: COMMIT again, or ROLLBACK
        }
        in_transaction_ = false;
        savepoints_.clear();
        MAPSQL_RETURN_IF_ERROR(committed);
        return done("COMMIT");
    }
    case NodeKind::kRollbackStmt:
    {
        if (!in_transaction_)
        {
            return NoTransaction();
        }
        if (name)
        {
            MAPSQL_ASSIGN_OR_RETURN(const std::size_t index, find());
            const Status undone = database_.RollbackTo(savepoints_[index].number);
            if (!undone.IsOk() && !database_.InTransaction())
            {
                in_transaction_ = false; // the whole transaction was rolled back
                savepoints_.clear();
                return undone;
            }
            MAPSQL_RETURN_IF_ERROR(undone);
            savepoints_.resize(index + 1);
            return done("ROLLBACK");
        }
        in_transaction_ = false;
        savepoints_.clear();
        MAPSQL_RETURN_IF_ERROR(database_.Rollback());
        return done("ROLLBACK");
    }
    case NodeKind::kSavepointStmt:
    {
        if (!in_transaction_)
        {
            return Status(ErrorCode::kInvalidArgument,
                          "SAVEPOINT works only inside a transaction (start one with BEGIN)");
        }
        MAPSQL_ASSIGN_OR_RETURN(const std::size_t number, database_.Savepoint());
        savepoints_.push_back({name.value_or(""), number});
        return done("SAVEPOINT");
    }
    case NodeKind::kReleaseStmt:
    {
        if (!in_transaction_)
        {
            return NoTransaction();
        }
        MAPSQL_ASSIGN_OR_RETURN(const std::size_t index, find());
        database_.Release(savepoints_[index].number);
        savepoints_.resize(index);
        return done("RELEASE");
    }
    default:
        return NotSupported(statement);
    }
}

Result<StatementResult> Session::RunKept(const SyntaxNode *statement, const ScriptNames &names)
{
    const FunctionCaller call = [this](std::string_view name, std::span<const Value> arguments)
    { return interpreter_->CallFunction(name, arguments); };
    static const StatementParameters kNoParameters;
    const StatementParameters &parameters =
        kept_parameters_ != nullptr ? *kept_parameters_ : kNoParameters;
    // Whether this run's parameters have the types the kept plan was bound with.
    const auto same_types = [&](const std::vector<LogicalType> &types)
    {
        return std::equal(types.begin(), types.end(), parameters.values.begin(),
                          parameters.values.end(), [](const LogicalType &type, const Value &value)
                          { return type == value.Type(); });
    };
    std::unique_ptr<KeptPlan> &kept = kept_slot_->plan_;
    std::unique_ptr<KeptPlan> once; // made for this run only: binding used a parameter's value
    KeptPlan *plan = nullptr;
    if (kept != nullptr && kept->schema_version == database_.SchemaVersion() &&
        kept->use_indexes == use_indexes_ && same_types(kept->parameter_types))
    {
        MAPSQL_RETURN_IF_ERROR(CheckPrivileges(database_, kept->bound));
        plan = kept.get();
    }
    else
    {
        kept.reset();
        ++plans_made_;
        auto fresh = std::make_unique<KeptPlan>();
        fresh->schema_version = database_.SchemaVersion();
        fresh->use_indexes = use_indexes_;
        for (const Value &value : parameters.values)
        {
            fresh->parameter_types.push_back(value.Type());
        }
        const SlotNames slotted(names, parameters);
        MAPSQL_ASSIGN_OR_RETURN(fresh->bound, BindPlanned(database_, statement, &slotted));
        MAPSQL_RETURN_IF_ERROR(CheckPrivileges(database_, fresh->bound));
        fresh->plan = Optimize(fresh->bound.plan->Clone(), OptimizeOptions{use_indexes_});
        int values = 0;
        fresh->batchable = OnlyValuesTakeParameters(*fresh->plan, values) && values == 1;
        fresh->run = std::make_unique<PlanRun>(database_, call);
        // Operators that can start over are built once and kept with the plan.
        MAPSQL_ASSIGN_OR_RETURN(
            std::unique_ptr<PhysicalOperator> root,
            BuildOperator(*fresh->plan, fresh->run->context, &fresh->run->changes));
        if (root->Reusable())
        {
            if (!fresh->bound.returns_rows)
            {
                root->OnlyCounted(); // the run counts its rows, and reads none of them
            }
            fresh->run->root = std::move(root);
        }
        if (slotted.ValueUsed())
        {
            once = std::move(fresh);
            plan = once.get();
        }
        else
        {
            kept = std::move(fresh);
            plan = kept.get();
        }
    }
    Result<StatementResult> result = [&]() -> Result<StatementResult>
    {
        if (kept_rows_.empty())
        {
            return RunWith(*plan->run, statement, plan->bound, *plan->plan, &parameters.values);
        }
        StatementResult total;
        const auto add = [&](StatementResult one)
        {
            if (total.columns.empty())
            {
                total.columns = std::move(one.columns);
                total.types = std::move(one.types);
            }
            std::move(one.rows.begin(), one.rows.end(), std::back_inserter(total.rows));
            if (one.changed)
            {
                total.changed = total.changed.value_or(0) + *one.changed;
            }
        };
        if (once != nullptr)
        {
            // Binding used the first row's values (a NULL, a function's constant argument), so
            // the plan is that row's only: each row is bound afresh.
            const std::span<const std::vector<Value>> rows = kept_rows_;
            kept_rows_ = {};
            for (const std::vector<Value> &row : rows)
            {
                kept_batch_->values = row;
                Result<StatementResult> ran = RunKept(statement, names);
                if (!ran.IsOk())
                {
                    kept_rows_ = rows;
                    return std::move(ran).GetStatus();
                }
                add(std::move(ran).Value());
            }
            kept_rows_ = rows;
            return total;
        }
        if (plan->batchable)
        {
            return RunWith(*plan->run, statement, plan->bound, *plan->plan, &kept_rows_[0],
                           kept_rows_);
        }
        // A batch whose plan takes parameters elsewhere: row by row, on the same plan.
        for (const std::vector<Value> &row : kept_rows_)
        {
            Result<StatementResult> ran =
                RunWith(*plan->run, statement, plan->bound, *plan->plan, &row);
            if (!ran.IsOk())
            {
                return std::move(ran).GetStatus();
            }
            add(std::move(ran).Value());
        }
        return total;
    }();
    // A run that changed the schema leaves the plan's pointers stale.
    if (kept != nullptr && kept->schema_version != database_.SchemaVersion())
    {
        kept.reset();
    }
    return result;
}

Status Session::Execute(const SyntaxNode *statement, const ResultSink &emit,
                        const StatementParameters *parameters, PlanSlot *slot)
{
    // RunSimple uses the slot for this statement only, not for the statements of a routine or
    // block it runs.
    struct KeptGuard
    {
        Session &session;
        ~KeptGuard()
        {
            session.kept_slot_ = nullptr;
            session.kept_statement_ = nullptr;
            session.kept_parameters_ = nullptr;
        }
    } guard{*this};
    kept_slot_ = slot;
    kept_statement_ = slot != nullptr ? statement : nullptr;
    kept_parameters_ = parameters;
    switch (statement->Kind())
    {
    case NodeKind::kBeginStmt:
    case NodeKind::kCommitStmt:
    case NodeKind::kRollbackStmt:
    case NodeKind::kSavepointStmt:
    case NodeKind::kReleaseStmt:
    {
        MAPSQL_ASSIGN_OR_RETURN(StatementResult result, RunTransactionStatement(statement));
        emit(std::move(result));
        return Status::Ok();
    }
    default:
        break;
    }
    return AsOneStatement([&] { return interpreter_->Execute(statement, emit, parameters); });
}

Status Session::AsOneStatement(FunctionRef<Status()> work)
{
    const Database::RunningStatement running(database_);
    if (!in_transaction_)
    {
        // Autocommit: the statement is a transaction of its own.
        MAPSQL_RETURN_IF_ERROR(database_.Begin());
        Status status = work();
        if (status.IsOk())
        {
            status = database_.Commit();
        }
        if (!status.IsOk() && database_.InTransaction())
        {
            static_cast<void>(database_.Rollback());
        }
        return status;
    }
    // Inside a transaction: the statement changes all or nothing.
    MAPSQL_ASSIGN_OR_RETURN(const std::size_t savepoint, database_.Savepoint());
    Status status = work();
    if (!status.IsOk())
    {
        if (Status undone = database_.RollbackTo(savepoint);
            !undone.IsOk() && !database_.InTransaction())
        {
            // Undoing the statement failed, which rolled back the whole transaction.
            in_transaction_ = false;
            savepoints_.clear();
            Status both(status.Code(), status.Message() + " (" + undone.Message() + ")");
            return status.Span() ? std::move(both).WithSpan(*status.Span()) : both;
        }
    }
    database_.Release(savepoint);
    return status;
}

Status Session::ExecuteBatch(const SyntaxNode *statement, const ResultSink &emit,
                             StatementParameters &parameters,
                             std::span<const std::vector<Value>> rows, PlanSlot *slot)
{
    switch (statement->Kind())
    {
    case NodeKind::kQuery:
    case NodeKind::kQueryStmt:
    case NodeKind::kInsertStmt:
    case NodeKind::kUpdateStmt:
    case NodeKind::kDeleteStmt:
        break;
    default:
        return Status(ErrorCode::kNotSupported,
                      "a batch runs a query, INSERT, UPDATE or DELETE, once for each row");
    }
    // One result for the whole batch: every row's changes and rows.
    StatementResult total;
    bool first = true;
    const ResultSink collect = [&](StatementResult result)
    {
        if (first)
        {
            total.columns = std::move(result.columns);
            total.types = std::move(result.types);
            first = false;
        }
        std::move(result.rows.begin(), result.rows.end(), std::back_inserter(total.rows));
        if (result.changed)
        {
            total.changed = total.changed.value_or(0) + *result.changed;
        }
    };
    // Rows are alike when each column's values have one type, NULLs aside: a NULL, of whatever
    // type, fits a column of any type (a loader's NULL-able column has them between its
    // values), and runs as a NULL of that type. The plan is bound with each column's first
    // value that isn't NULL.
    bool alike = !rows.empty();
    std::vector<Value> typed = alike ? rows[0] : std::vector<Value>();
    for (const std::vector<Value> &row : rows)
    {
        alike = alike && row.size() == typed.size();
        for (std::size_t i = 0; alike && i < row.size(); ++i)
        {
            if (typed[i].IsNull())
            {
                typed[i] = row[i];
            }
            else if (!row[i].IsNull() && row[i].Type() != typed[i].Type())
            {
                alike = false;
            }
        }
    }
    struct BatchGuard
    {
        Session &session;
        ~BatchGuard()
        {
            session.kept_slot_ = nullptr;
            session.kept_statement_ = nullptr;
            session.kept_parameters_ = nullptr;
            session.kept_rows_ = {};
            session.kept_batch_ = nullptr;
        }
    } guard{*this};
    const Status ran = AsOneStatement(
        [&]() -> Status
        {
            kept_slot_ = slot;
            kept_statement_ = slot != nullptr ? statement : nullptr;
            kept_parameters_ = &parameters;
            if (alike && slot != nullptr && interpreter_->HasNoScriptNames())
            {
                // Every row through one kept plan: RunKept gives it the rows.
                parameters.values = std::move(typed);
                kept_rows_ = rows;
                kept_batch_ = &parameters;
                return interpreter_->Execute(statement, collect, &parameters);
            }
            for (const std::vector<Value> &row : rows)
            {
                parameters.values = row;
                MAPSQL_RETURN_IF_ERROR(interpreter_->Execute(statement, collect, &parameters));
            }
            return Status::Ok();
        });
    MAPSQL_RETURN_IF_ERROR(ran);
    if (statement->Kind() != NodeKind::kQueryStmt && statement->Kind() != NodeKind::kQuery)
    {
        total.changed = total.changed.value_or(0);
        total.text =
            std::string(ChangeWord(statement->Kind())) + " " + std::to_string(*total.changed);
    }
    emit(std::move(total));
    return Status::Ok();
}

Result<StatementResult> Session::Execute(const SyntaxNode *statement)
{
    StatementResult last;
    MAPSQL_RETURN_IF_ERROR(
        Execute(statement, [&](StatementResult result) { last = std::move(result); }));
    return last;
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
        MAPSQL_RETURN_IF_ERROR(Execute(statement, [&](StatementResult result)
                                       { results.push_back(std::move(result)); }));
    }
    return results;
}

} // namespace mapsql
