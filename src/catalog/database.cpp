#include "catalog/database.h"

#include "common/crypto.h"
#include "common/utf8.h"
#include "storage/value_codec.h"

#include <algorithm>
#include <cassert>
#include <charconv>
#include <set>
#include <utility>

namespace mapsql
{
namespace
{

constexpr std::size_t kTablesSlot = 0;
constexpr std::size_t kColumnsSlot = 1;
constexpr std::size_t kConstraintsSlot = 2;
constexpr std::size_t kConstraintFields = 9;
constexpr std::size_t kViewsSlot = 3;
constexpr char kNameSeparator = '\x1F';
constexpr std::size_t kRoutinesSlot = 4;
constexpr std::size_t kUsersSlot = 5;
constexpr std::size_t kSettingsSlot = 6;
constexpr std::string_view kPasswordIterationsSetting = "password_iterations";
constexpr std::string_view kCatalogVersionSetting = "catalog_version";
// 2: mapsql_users has a superuser column.
constexpr std::uint32_t kCatalogVersion = 2;
constexpr std::size_t kUserFields = 6;
constexpr std::size_t kVersionOneUserFields = 5;
// More rounds than a client accepts in a challenge (client/remote.cpp) would lock everyone out.
constexpr std::uint32_t kMaxPasswordIterations = 10'000'000;

std::vector<LogicalType> SettingsTypes()
{
    return {LogicalType::Text(), LogicalType::Text()};
}

Status CheckPasswordIterations(std::uint64_t iterations)
{
    if (iterations < 1 || iterations > kMaxPasswordIterations)
    {
        return Status(ErrorCode::kInvalidArgument,
                      "password iterations must be from 1 to 10000000, not " +
                          std::to_string(iterations));
    }
    return Status::Ok();
}

// mapsql_users' columns; a version 1 catalog has the first five.
std::vector<LogicalType> UsersTypes(std::size_t fields = kUserFields)
{
    std::vector<LogicalType> types = {LogicalType::Text(),   LogicalType::Blob(),
                                      LogicalType::BigInt(), LogicalType::Blob(),
                                      LogicalType::Blob(),   LogicalType::Boolean()};
    types.resize(fields);
    return types;
}

std::vector<Value> UserRow(const UserSchema &user)
{
    if (!user.credentials)
    {
        return {Value::Text(user.name),
                Value::Null(LogicalType::Blob()),
                Value::Null(LogicalType::BigInt()),
                Value::Null(LogicalType::Blob()),
                Value::Null(LogicalType::Blob()),
                Value::Boolean(user.superuser)};
    }
    const ScramCredentials &c = *user.credentials;
    return {Value::Text(user.name),
            Value::Blob(c.salt),
            Value::BigInt(static_cast<std::int64_t>(c.iterations)),
            Value::Blob(c.stored_key),
            Value::Blob(c.server_key),
            Value::Boolean(user.superuser)};
}

// A user from a row of mapsql_users, of either version.
Result<UserSchema> UserFromRow(std::span<const Value> values)
{
    if (values[0].IsNull())
    {
        return DamagedFile("the catalog has a user without a name");
    }
    UserSchema user{std::string(values[0].GetBytes())};
    if (!values[1].IsNull())
    {
        if (values[2].IsNull() || values[3].IsNull() || values[4].IsNull() ||
            values[2].GetInteger() <= 0)
        {
            return DamagedFile("the catalog has a user with incomplete credentials");
        }
        user.credentials = ScramCredentials{
            std::string(values[1].GetBytes()), static_cast<std::uint32_t>(values[2].GetInteger()),
            std::string(values[3].GetBytes()), std::string(values[4].GetBytes())};
    }
    if (values.size() > kVersionOneUserFields)
    {
        user.superuser = !values[5].IsNull() && values[5].GetBoolean();
    }
    return user;
}

std::vector<LogicalType> RoutinesTypes()
{
    return {LogicalType::Text(), LogicalType::Text(), LogicalType::Text(), LogicalType::Text(),
            LogicalType::Text()};
}

std::vector<Value> RoutineRow(const RoutineSchema &routine)
{
    std::string parameters;
    for (std::size_t i = 0; i < routine.parameters.size(); ++i)
    {
        parameters += (i > 0 ? std::string(1, kNameSeparator) : std::string()) +
                      routine.parameters[i].name + " " + routine.parameters[i].type.ToString();
    }
    return {Value::Text(routine.name), Value::Text(routine.is_function ? "function" : "procedure"),
            Value::Text(parameters),
            routine.is_function ? Value::Text(routine.returns.ToString())
                                : Value::Null(LogicalType::Text()),
            Value::Text(routine.body)};
}

std::vector<LogicalType> ViewsTypes()
{
    return {LogicalType::Text(), LogicalType::Text(), LogicalType::Text()};
}

std::vector<Value> ViewRow(const ViewSchema &view)
{
    std::string columns;
    for (std::size_t i = 0; i < view.columns.size(); ++i)
    {
        columns += (i > 0 ? std::string(1, kNameSeparator) : std::string()) + view.columns[i];
    }
    return {Value::Text(view.name), Value::Text(columns), Value::Text(view.sql)};
}

// The layout of a table whose columns change as `sources` says: the same kind, the encodings of
// the columns kept, and for a hybrid layout the old groups (without dropped columns) plus one
// group for the new columns.
Result<Layout> AdjustLayout(const Layout &old, const std::vector<ColumnSource> &sources)
{
    const std::size_t count = sources.size();
    Layout layout;
    if (old.kind == LayoutKind::kHybrid)
    {
        layout.kind = LayoutKind::kHybrid;
        for (const ColumnGroup &group : old.groups)
        {
            ColumnGroup adjusted{{}, group.format};
            for (const std::uint32_t column : group.columns)
            {
                for (std::size_t i = 0; i < count; ++i)
                {
                    if (sources[i].from == column)
                    {
                        adjusted.columns.push_back(static_cast<std::uint32_t>(i));
                    }
                }
            }
            if (!adjusted.columns.empty())
            {
                layout.groups.push_back(std::move(adjusted));
            }
        }
        ColumnGroup added{{}, GroupFormat::kRow};
        for (std::size_t i = 0; i < count; ++i)
        {
            if (!sources[i].from)
            {
                added.columns.push_back(static_cast<std::uint32_t>(i));
            }
        }
        if (!added.columns.empty())
        {
            layout.groups.push_back(std::move(added));
        }
    }
    else
    {
        MAPSQL_ASSIGN_OR_RETURN(layout, BuiltInLayout(LayoutKindName(old.kind), count));
    }
    layout.row_group_size = old.row_group_size;
    layout.encodings.assign(count, Encoding::kPlain);
    for (std::size_t i = 0; i < count; ++i)
    {
        if (sources[i].from)
        {
            layout.encodings[i] = old.encodings[*sources[i].from];
        }
    }
    return layout;
}

std::vector<LogicalType> ConstraintsTypes()
{
    return std::vector<LogicalType>{
        LogicalType::BigInt(), LogicalType::Text(), LogicalType::Text(),
        LogicalType::Text(),   LogicalType::Text(), LogicalType::Text(),
        LogicalType::Text(),   LogicalType::Text(), LogicalType::Text()};
}

std::string PositionsText(const std::vector<std::uint32_t> &positions)
{
    std::string text;
    for (std::size_t i = 0; i < positions.size(); ++i)
    {
        text += (i > 0 ? "," : "") + std::to_string(positions[i]);
    }
    return text;
}

std::optional<std::vector<std::uint32_t>> ParsePositions(std::string_view text)
{
    std::vector<std::uint32_t> positions;
    if (text.empty())
    {
        return positions;
    }
    std::size_t start = 0;
    while (start <= text.size())
    {
        const std::size_t end = std::min(text.find(',', start), text.size());
        std::uint32_t value = 0;
        if (end == start)
        {
            return std::nullopt;
        }
        for (std::size_t i = start; i < end; ++i)
        {
            if (text[i] < '0' || text[i] > '9' || value > 100000)
            {
                return std::nullopt;
            }
            value = value * 10 + static_cast<std::uint32_t>(text[i] - '0');
        }
        positions.push_back(value);
        start = end + 1;
    }
    return positions;
}

std::optional<ConstraintKind> ConstraintKindFromName(std::string_view name)
{
    for (const ConstraintKind kind : {ConstraintKind::kPrimaryKey, ConstraintKind::kUnique,
                                      ConstraintKind::kCheck, ConstraintKind::kForeignKey})
    {
        if (ConstraintKindName(kind) == name)
        {
            return kind;
        }
    }
    return std::nullopt;
}

std::optional<ReferentialAction> ActionFromName(std::string_view name)
{
    for (const ReferentialAction action :
         {ReferentialAction::kNoAction, ReferentialAction::kRestrict, ReferentialAction::kCascade,
          ReferentialAction::kSetNull, ReferentialAction::kSetDefault})
    {
        if (ActionName(action) == name)
        {
            return action;
        }
    }
    return std::nullopt;
}

std::vector<Value> ConstraintRow(std::uint64_t table_id, const ConstraintSchema &constraint)
{
    const auto text_or_null = [](const std::string &text)
    { return text.empty() ? Value::Null(LogicalType::Text()) : Value::Text(text); };
    const bool foreign = constraint.kind == ConstraintKind::kForeignKey;
    return {Value::BigInt(static_cast<std::int64_t>(table_id)),
            Value::Text(std::string(ConstraintKindName(constraint.kind))),
            Value::Text(constraint.name),
            Value::Text(PositionsText(constraint.columns)),
            text_or_null(constraint.check_sql),
            text_or_null(constraint.references),
            foreign ? Value::Text(PositionsText(constraint.referenced_columns))
                    : Value::Null(LogicalType::Text()),
            Value::Text(std::string(ActionName(constraint.on_delete))),
            Value::Text(std::string(ActionName(constraint.on_update)))};
}

std::vector<LogicalType> TablesTypes()
{
    return {LogicalType::BigInt(), LogicalType::Text(), LogicalType::BigInt(), LogicalType::Text()};
}

std::vector<LogicalType> ColumnsTypes()
{
    return {LogicalType::BigInt(), LogicalType::Integer(), LogicalType::Text(),
            LogicalType::Text(),   LogicalType::Boolean(), LogicalType::Text()};
}

std::vector<std::uint32_t> AllColumns(std::size_t count)
{
    std::vector<std::uint32_t> columns(count);
    for (std::size_t i = 0; i < count; ++i)
    {
        columns[i] = static_cast<std::uint32_t>(i);
    }
    return columns;
}

// Whether |unscaled| < 10^precision.
bool FitsPrecision(std::int64_t unscaled, int precision)
{
    const std::uint64_t magnitude = unscaled < 0 ? ~static_cast<std::uint64_t>(unscaled) + 1
                                                 : static_cast<std::uint64_t>(unscaled);
    std::uint64_t limit = 1;
    for (int i = 0; i < precision; ++i)
    {
        limit *= 10;
    }
    return magnitude < limit;
}

} // namespace

std::string_view ConstraintKindName(ConstraintKind kind) noexcept
{
    switch (kind)
    {
    case ConstraintKind::kPrimaryKey:
        return "PRIMARY KEY";
    case ConstraintKind::kUnique:
        return "UNIQUE";
    case ConstraintKind::kCheck:
        return "CHECK";
    case ConstraintKind::kForeignKey:
        return "FOREIGN KEY";
    }
    return "?";
}

std::string_view ActionName(ReferentialAction action) noexcept
{
    switch (action)
    {
    case ReferentialAction::kNoAction:
        return "NO ACTION";
    case ReferentialAction::kRestrict:
        return "RESTRICT";
    case ReferentialAction::kCascade:
        return "CASCADE";
    case ReferentialAction::kSetNull:
        return "SET NULL";
    case ReferentialAction::kSetDefault:
        return "SET DEFAULT";
    }
    return "?";
}

std::vector<std::string> Table::ColumnNames() const
{
    std::vector<std::string> names;
    for (const ColumnSchema &column : columns_)
    {
        names.push_back(column.name);
    }
    return names;
}

std::vector<LogicalType> Table::ColumnTypes() const
{
    std::vector<LogicalType> types;
    for (const ColumnSchema &column : columns_)
    {
        types.push_back(column.type);
    }
    return types;
}

std::optional<std::uint32_t> Table::FindColumn(std::string_view name) const
{
    for (std::size_t i = 0; i < columns_.size(); ++i)
    {
        if (columns_[i].name == name)
        {
            return static_cast<std::uint32_t>(i);
        }
    }
    return std::nullopt;
}

Status Table::CheckRow(std::span<const Value> row) const
{
    if (row.size() != columns_.size())
    {
        return Status(ErrorCode::kInvalidArgument,
                      "the table " + name_ + " has " + std::to_string(columns_.size()) +
                          " columns, but the row has " + std::to_string(row.size()) + " values");
    }
    for (std::size_t i = 0; i < row.size(); ++i)
    {
        const ColumnSchema &column = columns_[i];
        const Value &value = row[i];
        const std::string where = "the column " + name_ + "." + column.name;
        if (value.IsNull())
        {
            if (column.not_null)
            {
                return Status(ErrorCode::kConstraintViolation, where + " can't be NULL");
            }
            continue;
        }
        if (!IsStorableAs(value, column.type))
        {
            return Status(ErrorCode::kTypeError, where + " is " + column.type.ToString() +
                                                     ", but the value is " +
                                                     value.Type().ToString());
        }
        if (column.type.IsVariableSize())
        {
            const std::string_view bytes = value.GetBytes();
            if (bytes.size() > kMaxValueSize)
            {
                return Status(ErrorCode::kDataError, where + ": values can be at most 1 GiB");
            }
            if (column.type.IsText())
            {
                std::size_t characters = 0;
                for (std::size_t at = 0; at < bytes.size(); ++characters)
                {
                    const Utf8Char c = DecodeUtf8(bytes, at);
                    if (!c.valid)
                    {
                        return Status(ErrorCode::kDataError, where + ": text must be valid UTF-8");
                    }
                    at += c.length;
                }
                if (column.type.Id() == TypeId::kVarchar && characters > column.type.MaxLength())
                {
                    return Status(ErrorCode::kDataError,
                                  where + " is " + column.type.ToString() + ", but the value has " +
                                      std::to_string(characters) + " characters");
                }
            }
        }
        if (column.type.Id() == TypeId::kDecimal &&
            !FitsPrecision(value.GetInteger(), column.type.Precision()))
        {
            return Status(ErrorCode::kDataError, where + " is " + column.type.ToString() +
                                                     ", too small for " + value.ToString());
        }
    }
    return Status::Ok();
}

Result<RowId> Table::Insert(std::span<const Value> row)
{
    MAPSQL_RETURN_IF_ERROR(CheckRow(row));
    return store_->Append(row);
}

Status Table::Delete(RowId id)
{
    return store_->Delete(id);
}

Result<RowId> Table::Update(RowId id, std::span<const Value> row)
{
    MAPSQL_RETURN_IF_ERROR(CheckRow(row));
    MAPSQL_ASSIGN_OR_RETURN(const bool live, store_->IsLive(id));
    if (!live)
    {
        return Status(ErrorCode::kNotFound, "there is no row " + std::to_string(id.Value()));
    }
    // Append first: if that fails, the old row is still there.
    MAPSQL_ASSIGN_OR_RETURN(const RowId new_id, store_->Append(row));
    MAPSQL_RETURN_IF_ERROR(store_->Delete(id));
    return new_id;
}

Result<std::vector<Value>> Table::Get(RowId id)
{
    std::vector<Value> row;
    MAPSQL_RETURN_IF_ERROR(store_->Get(id, AllColumns(columns_.size()), row));
    return row;
}

Status Table::Scan(const std::function<Status(RowId, std::span<const Value>)> &visit)
{
    return store_->Scan(AllColumns(columns_.size()), visit);
}

Status Table::Truncate()
{
    return store_->Truncate();
}

Result<std::unique_ptr<Database>> Database::Create(std::unique_ptr<File> file,
                                                   const DatabaseOptions &options)
{
    std::unique_ptr<Database> database(new Database());
    MAPSQL_ASSIGN_OR_RETURN(
        database->pager_, Pager::Create(std::move(file), {options.page_size, options.cache_pages}));
    database->password_iterations_ =
        options.password_iterations.value_or(kDefaultPasswordIterations);
    MAPSQL_RETURN_IF_ERROR(CheckPasswordIterations(database->password_iterations_));
    MAPSQL_RETURN_IF_ERROR(database->Bootstrap());
    return database;
}

Result<std::unique_ptr<Database>> Database::Open(std::unique_ptr<File> file,
                                                 const DatabaseOptions &options)
{
    std::unique_ptr<Database> database(new Database());
    MAPSQL_ASSIGN_OR_RETURN(database->pager_,
                            Pager::Open(std::move(file), {options.page_size, options.cache_pages}));
    // A file from before settings existed takes the given count, or the default.
    database->password_iterations_ =
        options.password_iterations.value_or(kDefaultPasswordIterations);
    MAPSQL_RETURN_IF_ERROR(database->Load());
    if (options.password_iterations &&
        *options.password_iterations != database->password_iterations_)
    {
        return Status(ErrorCode::kInvalidArgument,
                      "the database hashes passwords with " +
                          std::to_string(database->password_iterations_) + " rounds, not " +
                          std::to_string(*options.password_iterations) +
                          "; change that with mapsqld FILE --password-iterations N");
    }
    return database;
}

Result<std::unique_ptr<Database>> Database::OpenPath(const std::string &path,
                                                     const DatabaseOptions &options)
{
    MAPSQL_ASSIGN_OR_RETURN(std::unique_ptr<File> file, OpenOsFile(path, OpenMode::kOpenOrCreate));
    MAPSQL_ASSIGN_OR_RETURN(const std::uint64_t size, file->Size());
    return size == 0 ? Create(std::move(file), options) : Open(std::move(file), options);
}

Result<std::unique_ptr<Database>> Database::InMemory(const DatabaseOptions &options)
{
    return Create(std::make_unique<MemoryFile>(), options);
}

Database::~Database()
{
    if (pager_ != nullptr)
    {
        static_cast<void>(pager_->Flush());
    }
}

Status Database::Bootstrap()
{
    MAPSQL_ASSIGN_OR_RETURN(tables_, TableStore::Create(*pager_, TablesTypes(), RowLayout(4)));
    MAPSQL_ASSIGN_OR_RETURN(columns_, TableStore::Create(*pager_, ColumnsTypes(), RowLayout(6)));
    MAPSQL_ASSIGN_OR_RETURN(constraints_, TableStore::Create(*pager_, ConstraintsTypes(),
                                                             RowLayout(kConstraintFields)));
    pager_->SetRoot(kTablesSlot, tables_->Root());
    pager_->SetRoot(kColumnsSlot, columns_->Root());
    pager_->SetRoot(kConstraintsSlot, constraints_->Root());
    MAPSQL_ASSIGN_OR_RETURN(views_, TableStore::Create(*pager_, ViewsTypes(), RowLayout(3)));
    pager_->SetRoot(kViewsSlot, views_->Root());
    MAPSQL_ASSIGN_OR_RETURN(routines_, TableStore::Create(*pager_, RoutinesTypes(), RowLayout(5)));
    pager_->SetRoot(kRoutinesSlot, routines_->Root());
    MAPSQL_ASSIGN_OR_RETURN(users_,
                            TableStore::Create(*pager_, UsersTypes(), RowLayout(kUserFields)));
    pager_->SetRoot(kUsersSlot, users_->Root());
    MAPSQL_ASSIGN_OR_RETURN(settings_, TableStore::Create(*pager_, SettingsTypes(), RowLayout(2)));
    pager_->SetRoot(kSettingsSlot, settings_->Root());
    MAPSQL_RETURN_IF_ERROR(
        SetSetting(std::string(kPasswordIterationsSetting), std::to_string(password_iterations_)));
    MAPSQL_RETURN_IF_ERROR(
        SetSetting(std::string(kCatalogVersionSetting), std::to_string(kCatalogVersion)));
    return pager_->Flush();
}

Status Database::Load()
{
    const PageId tables_root = pager_->Root(kTablesSlot);
    const PageId columns_root = pager_->Root(kColumnsSlot);
    if (!tables_root.IsValid() || !columns_root.IsValid())
    {
        return DamagedFile("it has no catalog");
    }
    MAPSQL_ASSIGN_OR_RETURN(tables_,
                            TableStore::Open(*pager_, tables_root, TablesTypes(), RowLayout(4)));
    MAPSQL_ASSIGN_OR_RETURN(columns_,
                            TableStore::Open(*pager_, columns_root, ColumnsTypes(), RowLayout(6)));
    std::map<std::uint64_t, std::vector<std::pair<ConstraintSchema, RowId>>> constraints_of;
    if (const PageId constraints_root = pager_->Root(kConstraintsSlot); constraints_root.IsValid())
    {
        MAPSQL_ASSIGN_OR_RETURN(constraints_,
                                TableStore::Open(*pager_, constraints_root, ConstraintsTypes(),
                                                 RowLayout(kConstraintFields)));
        MAPSQL_RETURN_IF_ERROR(constraints_->Scan(
            AllColumns(kConstraintFields),
            [&](RowId row, std::span<const Value> values) -> Status
            {
                const auto text = [&](std::size_t i)
                { return values[i].IsNull() ? std::string() : std::string(values[i].GetBytes()); };
                ConstraintSchema constraint;
                const std::optional<ConstraintKind> kind = ConstraintKindFromName(text(1));
                const std::optional<std::vector<std::uint32_t>> columns = ParsePositions(text(3));
                const std::optional<std::vector<std::uint32_t>> referenced =
                    ParsePositions(text(6));
                const std::optional<ReferentialAction> on_delete = ActionFromName(text(7));
                const std::optional<ReferentialAction> on_update = ActionFromName(text(8));
                if (values[0].IsNull() || !kind || !columns || !referenced || !on_delete ||
                    !on_update)
                {
                    return DamagedFile("the catalog has a constraint it can't read");
                }
                constraint.kind = *kind;
                constraint.name = text(2);
                constraint.columns = *columns;
                constraint.check_sql = text(4);
                constraint.references = text(5);
                constraint.referenced_columns = *referenced;
                constraint.on_delete = *on_delete;
                constraint.on_update = *on_update;
                constraints_of[static_cast<std::uint64_t>(values[0].GetInteger())].emplace_back(
                    std::move(constraint), row);
                return Status::Ok();
            }));
    }
    else
    {
        // A file from before constraints: add their system table.
        MAPSQL_ASSIGN_OR_RETURN(constraints_, TableStore::Create(*pager_, ConstraintsTypes(),
                                                                 RowLayout(kConstraintFields)));
        pager_->SetRoot(kConstraintsSlot, constraints_->Root());
    }

    struct Columns
    {
        std::map<std::int64_t, std::pair<ColumnSchema, RowId>> by_position;
    };
    if (const PageId views_root = pager_->Root(kViewsSlot); views_root.IsValid())
    {
        MAPSQL_ASSIGN_OR_RETURN(views_,
                                TableStore::Open(*pager_, views_root, ViewsTypes(), RowLayout(3)));
        MAPSQL_RETURN_IF_ERROR(views_->Scan(
            AllColumns(3),
            [&](RowId row, std::span<const Value> values) -> Status
            {
                if (values[0].IsNull() || values[1].IsNull() || values[2].IsNull())
                {
                    return DamagedFile("the catalog has a view with missing fields");
                }
                ViewSchema view;
                view.name = std::string(values[0].GetBytes());
                view.sql = std::string(values[2].GetBytes());
                const std::string_view columns = values[1].GetBytes();
                for (std::size_t start = 0; start < columns.size();)
                {
                    const std::size_t end =
                        std::min(columns.find(kNameSeparator, start), columns.size());
                    view.columns.emplace_back(columns.substr(start, end - start));
                    start = end + 1;
                }
                std::string name = view.name;
                views_by_name_.emplace(std::move(name), StoredView{std::move(view), row});
                return Status::Ok();
            }));
    }
    else
    {
        MAPSQL_ASSIGN_OR_RETURN(views_, TableStore::Create(*pager_, ViewsTypes(), RowLayout(3)));
        pager_->SetRoot(kViewsSlot, views_->Root());
    }
    if (const PageId routines_root = pager_->Root(kRoutinesSlot); routines_root.IsValid())
    {
        MAPSQL_ASSIGN_OR_RETURN(
            routines_, TableStore::Open(*pager_, routines_root, RoutinesTypes(), RowLayout(5)));
        MAPSQL_RETURN_IF_ERROR(routines_->Scan(
            AllColumns(5),
            [&](RowId row, std::span<const Value> values) -> Status
            {
                if (values[0].IsNull() || values[1].IsNull() || values[2].IsNull() ||
                    values[4].IsNull())
                {
                    return DamagedFile("the catalog has a routine with missing fields");
                }
                RoutineSchema routine;
                routine.name = std::string(values[0].GetBytes());
                routine.is_function = values[1].GetBytes() == "function";
                const std::string_view parameters = values[2].GetBytes();
                for (std::size_t start = 0; start < parameters.size();)
                {
                    const std::size_t end =
                        std::min(parameters.find(kNameSeparator, start), parameters.size());
                    const std::string_view parameter = parameters.substr(start, end - start);
                    const std::size_t space = parameter.find(' ');
                    Result<LogicalType> type =
                        space == std::string_view::npos
                            ? Result<LogicalType>(DamagedFile("a parameter"))
                            : LogicalType::Parse(parameter.substr(space + 1));
                    if (!type.IsOk())
                    {
                        return DamagedFile("the catalog has a routine parameter it can't read");
                    }
                    routine.parameters.push_back({std::string(parameter.substr(0, space)), *type});
                    start = end + 1;
                }
                if (routine.is_function)
                {
                    Result<LogicalType> returns = values[3].IsNull()
                                                      ? Result<LogicalType>(DamagedFile("a result"))
                                                      : LogicalType::Parse(values[3].GetBytes());
                    if (!returns.IsOk())
                    {
                        return DamagedFile("the catalog has a function whose type it can't read");
                    }
                    routine.returns = *returns;
                }
                routine.body = std::string(values[4].GetBytes());
                std::string name = routine.name;
                routines_by_name_.emplace(std::move(name), StoredRoutine{std::move(routine), row});
                return Status::Ok();
            }));
    }
    else
    {
        MAPSQL_ASSIGN_OR_RETURN(routines_,
                                TableStore::Create(*pager_, RoutinesTypes(), RowLayout(5)));
        pager_->SetRoot(kRoutinesSlot, routines_->Root());
    }
    if (const PageId settings_root = pager_->Root(kSettingsSlot); settings_root.IsValid())
    {
        MAPSQL_ASSIGN_OR_RETURN(
            settings_, TableStore::Open(*pager_, settings_root, SettingsTypes(), RowLayout(2)));
        MAPSQL_RETURN_IF_ERROR(settings_->Scan(
            AllColumns(2),
            [&](RowId row, std::span<const Value> values) -> Status
            {
                if (values[0].IsNull() || values[1].IsNull())
                {
                    return DamagedFile("the catalog has a setting without a name or value");
                }
                settings_by_name_.insert_or_assign(
                    std::string(values[0].GetBytes()),
                    std::pair{std::string(values[1].GetBytes()), row});
                return Status::Ok();
            }));
        const auto iterations = settings_by_name_.find(kPasswordIterationsSetting);
        if (iterations == settings_by_name_.end())
        {
            return DamagedFile("the catalog has no password_iterations setting");
        }
        std::uint64_t count = 0;
        const std::string &text = iterations->second.first;
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), count);
        if (error != std::errc() || end != text.data() + text.size() ||
            !CheckPasswordIterations(count).IsOk())
        {
            return DamagedFile("the catalog's password_iterations setting isn't a valid count");
        }
        password_iterations_ = static_cast<std::uint32_t>(count);
    }
    else
    {
        MAPSQL_ASSIGN_OR_RETURN(settings_,
                                TableStore::Create(*pager_, SettingsTypes(), RowLayout(2)));
        pager_->SetRoot(kSettingsSlot, settings_->Root());
        MAPSQL_RETURN_IF_ERROR(SetSetting(std::string(kPasswordIterationsSetting),
                                          std::to_string(password_iterations_)));
    }
    std::uint32_t catalog_version = 1;
    if (const auto version = settings_by_name_.find(kCatalogVersionSetting);
        version != settings_by_name_.end())
    {
        const std::string &text = version->second.first;
        const auto [end, error] =
            std::from_chars(text.data(), text.data() + text.size(), catalog_version);
        if (error != std::errc() || end != text.data() + text.size() || catalog_version == 0)
        {
            return DamagedFile("the catalog's catalog_version setting isn't a version");
        }
        if (catalog_version > kCatalogVersion)
        {
            return Status(ErrorCode::kNotSupported,
                          "the database file is from a newer MapSQL (its catalog is version " +
                              text + "; this MapSQL reads up to " +
                              std::to_string(kCatalogVersion) + ")");
        }
    }
    const std::size_t user_fields = catalog_version >= 2 ? kUserFields : kVersionOneUserFields;
    std::vector<UserSchema> old_users; // from a version 1 catalog, to copy into the new table
    if (const PageId users_root = pager_->Root(kUsersSlot); users_root.IsValid())
    {
        MAPSQL_ASSIGN_OR_RETURN(
            users_,
            TableStore::Open(*pager_, users_root, UsersTypes(user_fields), RowLayout(user_fields)));
        MAPSQL_RETURN_IF_ERROR(users_->Scan(
            AllColumns(user_fields),
            [&](RowId row, std::span<const Value> values) -> Status
            {
                MAPSQL_ASSIGN_OR_RETURN(UserSchema user, UserFromRow(values));
                if (user_fields < kUserFields)
                {
                    old_users.push_back(std::move(user));
                    return Status::Ok();
                }
                std::string name = user.name;
                users_by_name_.emplace(std::move(name), StoredUser{std::move(user), row});
                return Status::Ok();
            }));
        if (user_fields < kUserFields)
        {
            // A version 1 table: copy its users into one with the superuser column (none of
            // them is a superuser), then free the old one.
            MAPSQL_RETURN_IF_ERROR(users_->Drop());
            users_.reset();
        }
    }
    if (users_ == nullptr)
    {
        MAPSQL_ASSIGN_OR_RETURN(users_,
                                TableStore::Create(*pager_, UsersTypes(), RowLayout(kUserFields)));
        pager_->SetRoot(kUsersSlot, users_->Root());
        for (UserSchema &user : old_users)
        {
            MAPSQL_RETURN_IF_ERROR(CreateUser(std::move(user)));
        }
    }
    if (catalog_version < kCatalogVersion)
    {
        MAPSQL_RETURN_IF_ERROR(
            SetSetting(std::string(kCatalogVersionSetting), std::to_string(kCatalogVersion)));
    }
    std::map<std::uint64_t, Columns> columns_of;
    MAPSQL_RETURN_IF_ERROR(columns_->Scan(
        AllColumns(6),
        [&](RowId row, std::span<const Value> values) -> Status
        {
            for (std::size_t i = 0; i < 5; ++i)
            {
                if (values[i].IsNull())
                {
                    return DamagedFile("the catalog has a column with missing fields");
                }
            }
            ColumnSchema column;
            column.name = std::string(values[2].GetBytes());
            Result<LogicalType> type = LogicalType::Parse(values[3].GetBytes());
            if (!type.IsOk())
            {
                return DamagedFile("the catalog has a column of an unknown type");
            }
            column.type = *type;
            column.not_null = values[4].GetBoolean();
            if (!values[5].IsNull())
            {
                column.default_sql = std::string(values[5].GetBytes());
            }
            const auto table = static_cast<std::uint64_t>(values[0].GetInteger());
            if (!columns_of[table]
                     .by_position.emplace(values[1].GetInteger(), std::pair(column, row))
                     .second)
            {
                return DamagedFile("the catalog has two columns in one position");
            }
            return Status::Ok();
        }));
    return tables_->Scan(
        AllColumns(4),
        [&](RowId row, std::span<const Value> values) -> Status
        {
            for (const Value &value : values)
            {
                if (value.IsNull())
                {
                    return DamagedFile("the catalog has a table with missing fields");
                }
            }
            const auto id = static_cast<std::uint64_t>(values[0].GetInteger());
            std::string name(values[1].GetBytes());
            std::vector<ColumnSchema> columns;
            std::vector<RowId> column_rows;
            std::int64_t expected = 0;
            for (const auto &[position, entry] : columns_of[id].by_position)
            {
                if (position != expected++)
                {
                    return DamagedFile("the catalog is missing a column of table " + name);
                }
                columns.push_back(entry.first);
                column_rows.push_back(entry.second);
            }
            if (columns.empty() || by_name_.contains(name))
            {
                return DamagedFile("the catalog's entry for table " + name + " is inconsistent");
            }
            MAPSQL_ASSIGN_OR_RETURN(
                std::unique_ptr<Table> table,
                LoadTable(id, name, PageId(static_cast<std::uint32_t>(values[2].GetInteger())),
                          std::string(values[3].GetBytes()), std::move(columns), row,
                          std::move(column_rows)));
            for (auto &[constraint, constraint_row] : constraints_of[id])
            {
                for (const std::uint32_t column : constraint.columns)
                {
                    if (column >= table->columns_.size())
                    {
                        return DamagedFile("a constraint of table " + name +
                                           " names a column it doesn't have");
                    }
                }
                table->constraints_.push_back(std::move(constraint));
                table->constraint_rows_.push_back(constraint_row);
            }
            next_id_ = std::max(next_id_, id + 1);
            by_name_.emplace(std::move(name), std::move(table));
            return Status::Ok();
        });
}

Result<std::unique_ptr<Table>> Database::LoadTable(std::uint64_t id, std::string name, PageId root,
                                                   const std::string &layout_json,
                                                   std::vector<ColumnSchema> columns,
                                                   RowId catalog_row,
                                                   std::vector<RowId> column_rows)
{
    std::unique_ptr<Table> table(new Table());
    table->id_ = id;
    table->name_ = std::move(name);
    table->columns_ = std::move(columns);
    table->catalog_row_ = catalog_row;
    table->column_rows_ = std::move(column_rows);
    Result<Layout> layout = ParseLayout(layout_json, table->ColumnNames());
    if (!layout.IsOk())
    {
        return DamagedFile("the catalog's layout for table " + table->name_ + " is invalid (" +
                           layout.GetStatus().Message() + ")");
    }
    MAPSQL_ASSIGN_OR_RETURN(table->store_,
                            TableStore::Open(*pager_, root, table->ColumnTypes(), *layout));
    return table;
}

Status Database::AddToCatalog(Table &table)
{
    const std::vector<Value> row = {
        Value::BigInt(static_cast<std::int64_t>(table.id_)), Value::Text(table.name_),
        Value::BigInt(table.store_->Root().Value()),
        Value::Text(LayoutToJsonText(table.GetLayout(), table.ColumnNames(), false))};
    MAPSQL_ASSIGN_OR_RETURN(table.catalog_row_, tables_->Append(row));
    table.column_rows_.clear();
    for (std::size_t i = 0; i < table.columns_.size(); ++i)
    {
        const ColumnSchema &column = table.columns_[i];
        const std::vector<Value> column_row = {Value::BigInt(static_cast<std::int64_t>(table.id_)),
                                               Value::Integer(static_cast<std::int32_t>(i)),
                                               Value::Text(column.name),
                                               Value::Text(column.type.ToString()),
                                               Value::Boolean(column.not_null),
                                               column.default_sql
                                                   ? Value::Text(*column.default_sql)
                                                   : Value::Null(LogicalType::Text())};
        MAPSQL_ASSIGN_OR_RETURN(const RowId id, columns_->Append(column_row));
        table.column_rows_.push_back(id);
    }
    table.constraint_rows_.clear();
    for (const ConstraintSchema &constraint : table.constraints_)
    {
        MAPSQL_ASSIGN_OR_RETURN(const RowId id,
                                constraints_->Append(ConstraintRow(table.id_, constraint)));
        table.constraint_rows_.push_back(id);
    }
    return Status::Ok();
}

Status Database::RemoveFromCatalog(Table &table)
{
    MAPSQL_RETURN_IF_ERROR(tables_->Delete(table.catalog_row_));
    for (const RowId row : table.column_rows_)
    {
        MAPSQL_RETURN_IF_ERROR(columns_->Delete(row));
    }
    for (const RowId row : table.constraint_rows_)
    {
        MAPSQL_RETURN_IF_ERROR(constraints_->Delete(row));
    }
    return Status::Ok();
}

Status Database::CheckConstraints(const TableSchema &schema) const
{
    const auto invalid = [](std::string message)
    { return Status(ErrorCode::kInvalidArgument, std::move(message)); };
    bool has_primary_key = false;
    std::set<std::string_view> names;
    for (const ConstraintSchema &constraint : schema.constraints)
    {
        if (!names.insert(constraint.name).second)
        {
            return Status(ErrorCode::kAlreadyExists,
                          "two constraints of " + schema.name + " are named " + constraint.name);
        }
        for (const std::uint32_t column : constraint.columns)
        {
            if (column >= schema.columns.size())
            {
                return invalid("the constraint " + constraint.name + " names a missing column");
            }
        }
        switch (constraint.kind)
        {
        case ConstraintKind::kPrimaryKey:
            if (has_primary_key)
            {
                return invalid("the table " + schema.name + " can have only one PRIMARY KEY");
            }
            has_primary_key = true;
            break;
        case ConstraintKind::kUnique:
        case ConstraintKind::kCheck:
            break;
        case ConstraintKind::kForeignKey:
        {
            // The referenced columns must be the table's primary key or have a UNIQUE
            // constraint, and match the referencing ones in number and kind of type.
            const bool self = constraint.references == schema.name;
            const Table *target = self ? nullptr : FindTable(constraint.references);
            if (!self && target == nullptr)
            {
                return Status(ErrorCode::kNotFound, "the FOREIGN KEY " + constraint.name +
                                                        " refers to a table that doesn't exist: " +
                                                        constraint.references);
            }
            const std::vector<ColumnSchema> &target_columns =
                self ? schema.columns : target->Columns();
            const std::vector<ConstraintSchema> &target_constraints =
                self ? schema.constraints : target->Constraints();
            if (constraint.referenced_columns.size() != constraint.columns.size())
            {
                return invalid("the FOREIGN KEY " + constraint.name + " has " +
                               std::to_string(constraint.columns.size()) +
                               " columns but refers to " +
                               std::to_string(constraint.referenced_columns.size()));
            }
            bool is_key = false;
            for (const ConstraintSchema &other : target_constraints)
            {
                if ((other.kind == ConstraintKind::kPrimaryKey ||
                     other.kind == ConstraintKind::kUnique) &&
                    std::set<std::uint32_t>(other.columns.begin(), other.columns.end()) ==
                        std::set<std::uint32_t>(constraint.referenced_columns.begin(),
                                                constraint.referenced_columns.end()))
                {
                    is_key = true;
                }
            }
            if (!is_key)
            {
                return invalid("the FOREIGN KEY " + constraint.name + " must refer to the " +
                               "PRIMARY KEY or UNIQUE columns of " + constraint.references);
            }
            for (std::size_t i = 0; i < constraint.columns.size(); ++i)
            {
                const LogicalType &mine = schema.columns[constraint.columns[i]].type;
                const std::uint32_t theirs_position = constraint.referenced_columns[i];
                if (theirs_position >= target_columns.size())
                {
                    return invalid("the constraint " + constraint.name + " names a missing column");
                }
                const LogicalType &theirs = target_columns[theirs_position].type;
                const bool both_numbers = (mine.IsInteger() || mine.Id() == TypeId::kDecimal) &&
                                          (theirs.IsInteger() || theirs.Id() == TypeId::kDecimal);
                if (!(mine == theirs) && !(mine.IsText() && theirs.IsText()) && !both_numbers)
                {
                    return Status(ErrorCode::kTypeError, "the FOREIGN KEY " + constraint.name +
                                                             " can't match " + mine.ToString() +
                                                             " with " + theirs.ToString());
                }
            }
            break;
        }
        }
    }
    return Status::Ok();
}

std::vector<Table *> Database::ReferencingTables(const Table &table) const
{
    std::vector<Table *> referencing;
    for (const auto &[name, other] : by_name_)
    {
        for (const ConstraintSchema &constraint : other->constraints_)
        {
            if (constraint.kind == ConstraintKind::kForeignKey &&
                constraint.references == table.name_)
            {
                referencing.push_back(other.get());
                break;
            }
        }
    }
    return referencing;
}

Result<Table *> Database::CreateTable(TableSchema schema, Layout layout)
{
    if (schema.name.empty())
    {
        return Status(ErrorCode::kInvalidArgument, "a table needs a name");
    }
    if (schema.name.starts_with(kSystemPrefix))
    {
        return Status(ErrorCode::kInvalidArgument,
                      "table names starting with mapsql_ are reserved for the catalog");
    }
    if (by_name_.contains(schema.name) || views_by_name_.contains(schema.name))
    {
        return Status(
            ErrorCode::kAlreadyExists,
            std::string(views_by_name_.contains(schema.name) ? "a view named " : "the table ") +
                schema.name + " already exists");
    }
    if (schema.columns.empty() || schema.columns.size() > kMaxColumns)
    {
        return Status(ErrorCode::kInvalidArgument, "a table has from 1 to 1000 columns");
    }
    std::set<std::string_view> names;
    for (const ColumnSchema &column : schema.columns)
    {
        assert(column.type.IsValid());
        if (!names.insert(column.name).second)
        {
            return Status(ErrorCode::kAlreadyExists,
                          "the column " + column.name + " appears twice in table " + schema.name);
        }
    }
    if (layout.encodings.size() != schema.columns.size())
    {
        return Status(ErrorCode::kInvalidArgument, "the layout doesn't match the table's columns");
    }
    MAPSQL_RETURN_IF_ERROR(CheckConstraints(schema));
    for (const ConstraintSchema &constraint : schema.constraints)
    {
        if (constraint.kind == ConstraintKind::kPrimaryKey)
        {
            for (const std::uint32_t column : constraint.columns)
            {
                schema.columns[column].not_null = true;
            }
        }
    }
    std::unique_ptr<Table> table(new Table());
    table->id_ = next_id_;
    table->name_ = schema.name;
    table->columns_ = std::move(schema.columns);
    table->constraints_ = std::move(schema.constraints);
    MAPSQL_ASSIGN_OR_RETURN(table->store_,
                            TableStore::Create(*pager_, table->ColumnTypes(), std::move(layout)));
    if (Status status = AddToCatalog(*table); !status.IsOk())
    {
        static_cast<void>(table->store_->Drop());
        return status;
    }
    ++next_id_;
    Table *created = table.get();
    by_name_.emplace(schema.name, std::move(table));
    return created;
}

Status Database::DropTable(std::string_view name)
{
    const auto it = by_name_.find(name);
    if (it == by_name_.end())
    {
        return Status(ErrorCode::kNotFound, "there is no table " + std::string(name));
    }
    Table &table = *it->second;
    for (const Table *other : ReferencingTables(table))
    {
        if (other != &table)
        {
            return Status(ErrorCode::kConstraintViolation,
                          "the table " + table.name_ + " can't be dropped: a FOREIGN KEY of " +
                              other->name_ + " refers to it");
        }
    }
    MAPSQL_RETURN_IF_ERROR(table.store_->Drop());
    MAPSQL_RETURN_IF_ERROR(RemoveFromCatalog(table));
    by_name_.erase(it);
    return Status::Ok();
}

Table *Database::FindTable(std::string_view name) const
{
    const auto it = by_name_.find(name);
    return it == by_name_.end() ? nullptr : it->second.get();
}

std::vector<Table *> Database::Tables() const
{
    std::vector<Table *> tables;
    for (const auto &[name, table] : by_name_)
    {
        tables.push_back(table.get());
    }
    return tables;
}

Status Database::ChangeLayout(std::string_view name, Layout layout)
{
    Table *table = FindTable(name);
    if (table == nullptr)
    {
        return Status(ErrorCode::kNotFound, "there is no table " + std::string(name));
    }
    if (layout.encodings.size() != table->columns_.size())
    {
        return Status(ErrorCode::kInvalidArgument, "the layout doesn't match the table's columns");
    }
    MAPSQL_ASSIGN_OR_RETURN(std::unique_ptr<TableStore> rewritten,
                            TableStore::Create(*pager_, table->ColumnTypes(), std::move(layout)));
    const Status copied = table->Scan([&](RowId, std::span<const Value> row)
                                      { return rewritten->Append(row).GetStatus(); });
    if (!copied.IsOk())
    {
        static_cast<void>(rewritten->Drop());
        return copied;
    }
    std::unique_ptr<TableStore> old = std::exchange(table->store_, std::move(rewritten));
    MAPSQL_RETURN_IF_ERROR(tables_->Delete(table->catalog_row_));
    const std::vector<Value> row = {
        Value::BigInt(static_cast<std::int64_t>(table->id_)), Value::Text(table->name_),
        Value::BigInt(table->store_->Root().Value()),
        Value::Text(LayoutToJsonText(table->GetLayout(), table->ColumnNames(), false))};
    MAPSQL_ASSIGN_OR_RETURN(table->catalog_row_, tables_->Append(row));
    return old->Drop();
}

Result<std::string> Database::LayoutJson(std::string_view name, bool pretty) const
{
    const Table *table = FindTable(name);
    if (table == nullptr)
    {
        return Status(ErrorCode::kNotFound, "there is no table " + std::string(name));
    }
    return LayoutToJsonText(table->GetLayout(), table->ColumnNames(), pretty);
}

Status Database::RewriteTable(std::string_view name, std::vector<ColumnSchema> columns,
                              std::vector<ConstraintSchema> constraints,
                              std::vector<ColumnSource> sources, const Converter &convert)
{
    Table *table = FindTable(name);
    if (table == nullptr)
    {
        return Status(ErrorCode::kNotFound, "there is no table " + std::string(name));
    }
    if (columns.empty() || columns.size() > kMaxColumns || sources.size() != columns.size())
    {
        return Status(ErrorCode::kInvalidArgument, "a table has from 1 to 1000 columns");
    }
    std::set<std::string_view> names;
    for (const ColumnSchema &column : columns)
    {
        if (!names.insert(column.name).second)
        {
            return Status(ErrorCode::kAlreadyExists,
                          "the column " + column.name + " appears twice in table " + table->name_);
        }
    }
    MAPSQL_RETURN_IF_ERROR(CheckConstraints(TableSchema{table->name_, columns, constraints}));
    for (const ConstraintSchema &constraint : constraints)
    {
        if (constraint.kind == ConstraintKind::kPrimaryKey)
        {
            for (const std::uint32_t column : constraint.columns)
            {
                columns[column].not_null = true;
            }
        }
    }
    // Where each old column goes, for the foreign keys that refer to this table.
    std::map<std::uint32_t, std::uint32_t> moved;
    for (std::size_t i = 0; i < sources.size(); ++i)
    {
        if (sources[i].from)
        {
            moved[*sources[i].from] = static_cast<std::uint32_t>(i);
        }
    }
    std::vector<Table *> referencing = ReferencingTables(*table);
    for (const Table *other : referencing)
    {
        for (const ConstraintSchema &constraint : other->constraints_)
        {
            if (constraint.kind != ConstraintKind::kForeignKey ||
                constraint.references != table->name_ || other == table)
            {
                continue;
            }
            for (const std::uint32_t column : constraint.referenced_columns)
            {
                if (!moved.contains(column))
                {
                    return Status(ErrorCode::kConstraintViolation,
                                  "the FOREIGN KEY " + constraint.name + " of " + other->name_ +
                                      " refers to the column " + table->columns_[column].name);
                }
            }
        }
    }
    MAPSQL_ASSIGN_OR_RETURN(Layout layout, AdjustLayout(table->GetLayout(), sources));
    std::vector<LogicalType> types;
    for (const ColumnSchema &column : columns)
    {
        types.push_back(column.type);
    }
    MAPSQL_ASSIGN_OR_RETURN(std::unique_ptr<TableStore> rewritten,
                            TableStore::Create(*pager_, types, std::move(layout)));
    // Copy the rows, checking each against the new columns.
    std::unique_ptr<Table> check(new Table());
    check->name_ = table->name_;
    check->columns_ = columns;
    const Status copied = table->Scan(
        [&](RowId, std::span<const Value> old_row) -> Status
        {
            std::vector<Value> row;
            for (std::size_t i = 0; i < sources.size(); ++i)
            {
                if (!sources[i].from)
                {
                    row.push_back(sources[i].fill);
                    continue;
                }
                const Value &value = old_row[*sources[i].from];
                if (value.IsNull() || value.Type() == columns[i].type)
                {
                    row.push_back(value.IsNull() ? Value::Null(columns[i].type) : value);
                    continue;
                }
                MAPSQL_ASSIGN_OR_RETURN(Value converted, convert(value, columns[i].type));
                row.push_back(std::move(converted));
            }
            MAPSQL_RETURN_IF_ERROR(check->CheckRow(row));
            return rewritten->Append(row).GetStatus();
        });
    if (!copied.IsOk())
    {
        static_cast<void>(rewritten->Drop());
        return copied;
    }
    MAPSQL_RETURN_IF_ERROR(RemoveFromCatalog(*table));
    std::unique_ptr<TableStore> old = std::exchange(table->store_, std::move(rewritten));
    table->columns_ = std::move(columns);
    table->constraints_ = std::move(constraints);
    MAPSQL_RETURN_IF_ERROR(AddToCatalog(*table));
    for (Table *other : referencing)
    {
        if (other == table)
        {
            continue;
        }
        for (ConstraintSchema &constraint : other->constraints_)
        {
            if (constraint.kind == ConstraintKind::kForeignKey &&
                constraint.references == table->name_)
            {
                for (std::uint32_t &column : constraint.referenced_columns)
                {
                    column = moved.at(column);
                }
            }
        }
        MAPSQL_RETURN_IF_ERROR(RemoveFromCatalog(*other));
        MAPSQL_RETURN_IF_ERROR(AddToCatalog(*other));
    }
    return old->Drop();
}

Status Database::RenameTable(std::string_view name, std::string new_name)
{
    const auto it = by_name_.find(name);
    if (it == by_name_.end())
    {
        return Status(ErrorCode::kNotFound, "there is no table " + std::string(name));
    }
    if (new_name.starts_with(kSystemPrefix))
    {
        return Status(ErrorCode::kInvalidArgument,
                      "table names starting with mapsql_ are reserved for the catalog");
    }
    if (by_name_.contains(new_name) || views_by_name_.contains(new_name))
    {
        return Status(ErrorCode::kAlreadyExists, "the name " + new_name + " is taken");
    }
    std::unique_ptr<Table> table = std::move(it->second);
    by_name_.erase(it);
    const std::string old_name = table->name_;
    std::vector<Table *> referencing = ReferencingTables(*table);
    MAPSQL_RETURN_IF_ERROR(RemoveFromCatalog(*table));
    table->name_ = new_name;
    for (ConstraintSchema &constraint : table->constraints_)
    {
        if (constraint.kind == ConstraintKind::kForeignKey && constraint.references == old_name)
        {
            constraint.references = new_name; // it refers to itself
        }
    }
    MAPSQL_RETURN_IF_ERROR(AddToCatalog(*table));
    by_name_.emplace(new_name, std::move(table));
    for (Table *other : referencing)
    {
        for (ConstraintSchema &constraint : other->constraints_)
        {
            if (constraint.kind == ConstraintKind::kForeignKey && constraint.references == old_name)
            {
                constraint.references = new_name;
            }
        }
        MAPSQL_RETURN_IF_ERROR(RemoveFromCatalog(*other));
        MAPSQL_RETURN_IF_ERROR(AddToCatalog(*other));
    }
    return Status::Ok();
}

Status Database::CreateView(ViewSchema view)
{
    if (view.name.starts_with(kSystemPrefix))
    {
        return Status(ErrorCode::kInvalidArgument,
                      "names starting with mapsql_ are reserved for the catalog");
    }
    if (by_name_.contains(view.name) || views_by_name_.contains(view.name))
    {
        return Status(ErrorCode::kAlreadyExists,
                      std::string(by_name_.contains(view.name) ? "a table named " : "the view ") +
                          view.name + " already exists");
    }
    MAPSQL_ASSIGN_OR_RETURN(const RowId row, views_->Append(ViewRow(view)));
    std::string name = view.name;
    views_by_name_.emplace(std::move(name), StoredView{std::move(view), row});
    return Status::Ok();
}

Status Database::DropView(std::string_view name)
{
    const auto it = views_by_name_.find(name);
    if (it == views_by_name_.end())
    {
        return Status(ErrorCode::kNotFound, "there is no view " + std::string(name));
    }
    MAPSQL_RETURN_IF_ERROR(views_->Delete(it->second.row));
    views_by_name_.erase(it);
    return Status::Ok();
}

const ViewSchema *Database::FindView(std::string_view name) const
{
    const auto it = views_by_name_.find(name);
    return it == views_by_name_.end() ? nullptr : &it->second.schema;
}

std::vector<const ViewSchema *> Database::Views() const
{
    std::vector<const ViewSchema *> views;
    for (const auto &[name, view] : views_by_name_)
    {
        views.push_back(&view.schema);
    }
    return views;
}

Status Database::CreateRoutine(RoutineSchema routine)
{
    if (routine.name.starts_with(kSystemPrefix))
    {
        return Status(ErrorCode::kInvalidArgument,
                      "names starting with mapsql_ are reserved for the catalog");
    }
    if (routines_by_name_.contains(routine.name))
    {
        return Status(ErrorCode::kAlreadyExists,
                      std::string(routines_by_name_.at(routine.name).schema.is_function
                                      ? "the function "
                                      : "the procedure ") +
                          routine.name + " already exists");
    }
    MAPSQL_ASSIGN_OR_RETURN(const RowId row, routines_->Append(RoutineRow(routine)));
    std::string name = routine.name;
    routines_by_name_.emplace(std::move(name), StoredRoutine{std::move(routine), row});
    return Status::Ok();
}

Status Database::DropRoutine(std::string_view name)
{
    const auto it = routines_by_name_.find(name);
    if (it == routines_by_name_.end())
    {
        return Status(ErrorCode::kNotFound,
                      "there is no function or procedure " + std::string(name));
    }
    MAPSQL_RETURN_IF_ERROR(routines_->Delete(it->second.row));
    routines_by_name_.erase(it);
    return Status::Ok();
}

const RoutineSchema *Database::FindRoutine(std::string_view name) const
{
    const auto it = routines_by_name_.find(name);
    return it == routines_by_name_.end() ? nullptr : &it->second.schema;
}

std::vector<const RoutineSchema *> Database::Routines() const
{
    std::vector<const RoutineSchema *> routines;
    for (const auto &[name, routine] : routines_by_name_)
    {
        routines.push_back(&routine.schema);
    }
    return routines;
}

Status Database::CreateUser(UserSchema user)
{
    if (user.name.empty())
    {
        return Status(ErrorCode::kInvalidArgument, "a user needs a name");
    }
    if (users_by_name_.contains(user.name))
    {
        return Status(ErrorCode::kAlreadyExists, "the user " + user.name + " already exists");
    }
    MAPSQL_ASSIGN_OR_RETURN(const RowId row, users_->Append(UserRow(user)));
    std::string name = user.name;
    users_by_name_.emplace(std::move(name), StoredUser{std::move(user), row});
    return Status::Ok();
}

Status Database::ReplaceUser(UserSchema user)
{
    const auto it = users_by_name_.find(user.name);
    if (it == users_by_name_.end())
    {
        return Status(ErrorCode::kNotFound, "there is no user " + user.name);
    }
    MAPSQL_ASSIGN_OR_RETURN(const RowId row, users_->Append(UserRow(user)));
    MAPSQL_RETURN_IF_ERROR(users_->Delete(it->second.row));
    it->second = StoredUser{std::move(user), row};
    return Status::Ok();
}

Status Database::DropUser(std::string_view name)
{
    const auto it = users_by_name_.find(name);
    if (it == users_by_name_.end())
    {
        return Status(ErrorCode::kNotFound, "there is no user " + std::string(name));
    }
    MAPSQL_RETURN_IF_ERROR(users_->Delete(it->second.row));
    users_by_name_.erase(it);
    return Status::Ok();
}

Status Database::SetPasswordIterations(std::uint32_t iterations)
{
    MAPSQL_RETURN_IF_ERROR(CheckPasswordIterations(iterations));
    MAPSQL_RETURN_IF_ERROR(
        SetSetting(std::string(kPasswordIterationsSetting), std::to_string(iterations)));
    password_iterations_ = iterations;
    return Status::Ok();
}

Result<std::string> Database::Secret(std::string_view name, std::size_t size)
{
    if (const auto it = settings_by_name_.find(name); it != settings_by_name_.end())
    {
        const std::string &hex = it->second.first;
        const auto digit = [](char c) -> int
        {
            if (c >= '0' && c <= '9')
            {
                return c - '0';
            }
            return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        };
        std::string bytes;
        for (std::size_t i = 0; i + 1 < hex.size(); i += 2)
        {
            const int high = digit(hex[i]);
            const int low = digit(hex[i + 1]);
            if (high < 0 || low < 0)
            {
                break;
            }
            bytes += static_cast<char>(high * 16 + low);
        }
        if (bytes.size() != size || hex.size() != 2 * size)
        {
            return DamagedFile("the catalog's " + std::string(name) + " setting isn't " +
                               std::to_string(size) + " bytes in hexadecimal");
        }
        return bytes;
    }
    MAPSQL_ASSIGN_OR_RETURN(std::string bytes, RandomString(size));
    MAPSQL_RETURN_IF_ERROR(SetSetting(std::string(name), ToHex(AsBytes(bytes))));
    return bytes;
}

Status Database::SetSetting(const std::string &name, std::string value)
{
    const std::vector<Value> values = {Value::Text(name), Value::Text(value)};
    MAPSQL_ASSIGN_OR_RETURN(const RowId row, settings_->Append(values));
    const auto it = settings_by_name_.find(name);
    if (it != settings_by_name_.end())
    {
        MAPSQL_RETURN_IF_ERROR(settings_->Delete(it->second.second));
        it->second = {std::move(value), row};
    }
    else
    {
        settings_by_name_.emplace(name, std::pair{std::move(value), row});
    }
    return Status::Ok();
}

const UserSchema *Database::FindUser(std::string_view name) const
{
    const auto it = users_by_name_.find(name);
    return it == users_by_name_.end() ? nullptr : &it->second.schema;
}

std::vector<const UserSchema *> Database::Users() const
{
    std::vector<const UserSchema *> users;
    for (const auto &[name, user] : users_by_name_)
    {
        users.push_back(&user.schema);
    }
    return users;
}

Status Database::Flush()
{
    return pager_->Flush();
}

} // namespace mapsql
