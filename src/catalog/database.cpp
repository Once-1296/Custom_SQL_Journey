#include "catalog/database.h"

#include "common/crypto.h"
#include "common/endian.h"
#include "common/sql_text.h"
#include "common/utf8.h"
#include "index/key.h"
#include "storage/value_codec.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <charconv>
#include <cstring>
#include <set>
#include <thread>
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
// 3: tables other than the catalog's may have compact records (TableStore); the catalog's own
//    keep wide ones, so that MapSQL 2.0 can still read them and refuse the file as newer.
// 4: B+tree nodes may have a key-length hint (index/btree.cpp), which MapSQL 2.x would read past
//    but not keep up to date when it changed a node; it refuses the file instead.
constexpr std::uint32_t kCatalogVersion = 4;
constexpr std::size_t kUserFields = 6;
constexpr std::size_t kVersionOneUserFields = 5;
constexpr std::size_t kIndexesSlot = 7;
constexpr std::size_t kRolesSlot = 8;
constexpr std::size_t kMembersSlot = 9;
constexpr std::size_t kGrantsSlot = 10;
constexpr std::size_t kOwnersSlot = 11;
constexpr std::size_t kIndexFields = 8;

std::vector<LogicalType> IndexesTypes()
{
    return {LogicalType::Text(), LogicalType::BigInt(), LogicalType::Text(), LogicalType::Boolean(),
            LogicalType::Text(), LogicalType::Text(),   LogicalType::Text(), LogicalType::BigInt()};
}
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

std::vector<Value> IndexRow(std::uint64_t table_id, const TableIndex &index)
{
    const IndexSchema &schema = index.Schema();
    std::vector<std::uint32_t> descending;
    for (std::size_t i = 0; i < schema.descending.size(); ++i)
    {
        if (schema.descending[i])
        {
            descending.push_back(static_cast<std::uint32_t>(i));
        }
    }
    return {Value::Text(schema.name),
            Value::BigInt(static_cast<std::int64_t>(table_id)),
            Value::Text(std::string(IndexKindName(schema.kind))),
            Value::Boolean(schema.unique),
            Value::Text(PositionsText(schema.columns)),
            Value::Text(PositionsText(descending)),
            Value::Text(schema.constraint),
            Value::BigInt(index.Root().Value())};
}

// "(email) = ('ada@example.com')", for messages about a key.
std::string DescribeIndexKey(const std::vector<ColumnSchema> &columns, const IndexSchema &index,
                             std::span<const Value> row)
{
    std::string names;
    std::string values;
    for (std::size_t i = 0; i < index.columns.size(); ++i)
    {
        const Value &value = row[index.columns[i]];
        names += (i > 0 ? ", " : "") + columns[index.columns[i]].name;
        values += (i > 0 ? ", " : "") + (value.Type().IsText() && !value.IsNull()
                                             ? QuoteSqlString(value.GetBytes())
                                             : value.ToString());
    }
    return "(" + names + ") = (" + values + ")";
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
        // Only for an error message: made for every column of every row, it showed up in inserts.
        const auto where = [&] { return "the column " + name_ + "." + column.name; };
        if (value.IsNull())
        {
            if (column.not_null)
            {
                return Status(ErrorCode::kConstraintViolation, where() + " can't be NULL");
            }
            continue;
        }
        if (!IsStorableAs(value, column.type))
        {
            return Status(ErrorCode::kTypeError, where() + " is " + column.type.ToString() +
                                                     ", but the value is " +
                                                     value.Type().ToString());
        }
        if (column.type.IsVariableSize())
        {
            const std::string_view bytes = value.GetBytes();
            if (bytes.size() > kMaxValueSize)
            {
                return Status(ErrorCode::kDataError, where() + ": values can be at most 1 GiB");
            }
            if (column.type.IsText())
            {
                // ASCII, most text, is valid UTF-8 with a character a byte: checked eight bytes
                // at a time, the rest decoded.
                std::size_t ascii = 0;
                for (std::uint64_t word = 0; ascii + 8 <= bytes.size(); ascii += 8)
                {
                    std::memcpy(&word, bytes.data() + ascii, sizeof(word));
                    if ((word & 0x8080'8080'8080'8080) != 0)
                    {
                        break;
                    }
                }
                while (ascii < bytes.size() && static_cast<unsigned char>(bytes[ascii]) < 0x80)
                {
                    ++ascii;
                }
                std::size_t characters = ascii;
                for (std::size_t at = ascii; at < bytes.size(); ++characters)
                {
                    const Utf8Char c = DecodeUtf8(bytes, at);
                    if (!c.valid)
                    {
                        return Status(ErrorCode::kDataError,
                                      where() + ": text must be valid UTF-8");
                    }
                    at += c.length;
                }
                if (column.type.Id() == TypeId::kVarchar && characters > column.type.MaxLength())
                {
                    return Status(ErrorCode::kDataError, where() + " is " + column.type.ToString() +
                                                             ", but the value has " +
                                                             std::to_string(characters) +
                                                             " characters");
                }
            }
        }
        if (column.type.Id() == TypeId::kDecimal &&
            !FitsPrecision(value.GetInteger(), column.type.Precision()))
        {
            return Status(ErrorCode::kDataError, where() + " is " + column.type.ToString() +
                                                     ", too small for " + value.ToString());
        }
    }
    return Status::Ok();
}

TableIndex *Table::FindIndex(std::string_view name) const
{
    for (const std::unique_ptr<TableIndex> &index : indexes_)
    {
        if (index->Schema().name == name)
        {
            return index.get();
        }
    }
    return nullptr;
}

TableIndex *Table::ConstraintIndex(std::string_view constraint) const
{
    for (const std::unique_ptr<TableIndex> &index : indexes_)
    {
        if (!index->Schema().constraint.empty() && index->Schema().constraint == constraint)
        {
            return index.get();
        }
    }
    return nullptr;
}

Status Table::CheckKeys(std::span<const Value> row) const
{
    for (const std::unique_ptr<TableIndex> &index : indexes_)
    {
        MAPSQL_RETURN_IF_ERROR(index->CheckKey(row));
    }
    return Status::Ok();
}

Result<RowId> Table::Insert(std::span<const Value> row)
{
    MAPSQL_RETURN_IF_ERROR(CheckRow(row));
    return InsertChecked(row);
}

Result<RowId> Table::InsertChecked(std::span<const Value> row)
{
    MAPSQL_RETURN_IF_ERROR(CheckKeys(row));
    MAPSQL_ASSIGN_OR_RETURN(const RowId id, store_->Append(row));
    for (const std::unique_ptr<TableIndex> &index : indexes_)
    {
        MAPSQL_RETURN_IF_ERROR(index->Add(row, id));
    }
    return id;
}

Status Table::Delete(RowId id)
{
    if (!indexes_.empty())
    {
        MAPSQL_ASSIGN_OR_RETURN(const std::vector<Value> row, Get(id));
        for (const std::unique_ptr<TableIndex> &index : indexes_)
        {
            MAPSQL_RETURN_IF_ERROR(index->Remove(row, id));
        }
    }
    return store_->Delete(id);
}

Status Table::DeleteMany(std::span<const RowId> ids)
{
    // A zone map keeps its bounds when rows go (ZoneMapIndex::Remove does nothing).
    const bool values =
        std::any_of(indexes_.begin(), indexes_.end(), [](const std::unique_ptr<TableIndex> &index)
                    { return index->Kind() != IndexKind::kZoneMap; });
    for (std::size_t i = 0; i < ids.size() && values; ++i)
    {
        MAPSQL_ASSIGN_OR_RETURN(const std::vector<Value> row, Get(ids[i]));
        for (const std::unique_ptr<TableIndex> &index : indexes_)
        {
            MAPSQL_RETURN_IF_ERROR(index->Remove(row, ids[i]));
        }
    }
    return store_->DeleteMany(ids);
}

Result<RowId> Table::Update(RowId id, std::span<const Value> row)
{
    MAPSQL_RETURN_IF_ERROR(CheckRow(row));
    MAPSQL_RETURN_IF_ERROR(CheckKeys(row));
    MAPSQL_ASSIGN_OR_RETURN(const std::vector<Value> old, Get(id));
    // Values compare by their stored identity, so 0 and -0, or a value and its cast, count as
    // changed.
    std::vector<std::uint32_t> changed;
    for (std::uint32_t i = 0; i < row.size(); ++i)
    {
        if (!(old[i] == row[i]))
        {
            changed.push_back(i);
        }
    }
    if (changed.empty())
    {
        return id;
    }
    return UpdateColumns(id, row, changed, &old);
}

Result<RowId> Table::Update(RowId id, std::span<const Value> row,
                            std::span<const std::uint32_t> written)
{
    MAPSQL_RETURN_IF_ERROR(CheckRow(row));
    MAPSQL_RETURN_IF_ERROR(CheckKeys(row));
    return UpdateColumns(id, row, written, nullptr);
}

Result<RowId> Table::UpdateColumns(RowId id, std::span<const Value> row,
                                   std::span<const std::uint32_t> changed,
                                   const std::vector<Value> *stored)
{
    // Most updates change no column a B+tree or hash index holds: the row is changed where it is,
    // keeping its ID, and only zone maps (whose bounds may widen) hear of it.
    const auto covers = [&](const std::unique_ptr<TableIndex> &index)
    {
        const std::vector<std::uint32_t> &columns = index->Schema().columns;
        return std::any_of(columns.begin(), columns.end(), [&](std::uint32_t column)
                           { return std::ranges::find(changed, column) != changed.end(); });
    };
    if (std::none_of(indexes_.begin(), indexes_.end(), [&](const std::unique_ptr<TableIndex> &index)
                     { return index->Kind() != IndexKind::kZoneMap && covers(index); }))
    {
        MAPSQL_ASSIGN_OR_RETURN(const bool replaced, store_->Replace(id, row, changed));
        if (replaced)
        {
            for (const std::unique_ptr<TableIndex> &index : indexes_)
            {
                if (index->Kind() == IndexKind::kZoneMap && covers(index))
                {
                    MAPSQL_RETURN_IF_ERROR(index->Add(row, id)); // its bounds may widen
                }
            }
            return id;
        }
    }
    MAPSQL_ASSIGN_OR_RETURN(const bool live, store_->IsLive(id));
    if (!live)
    {
        return Status(ErrorCode::kNotFound, "there is no row " + std::to_string(id.Value()));
    }
    std::vector<Value> old;
    if (stored != nullptr)
    {
        old = *stored;
    }
    else if (!indexes_.empty())
    {
        MAPSQL_ASSIGN_OR_RETURN(old, Get(id));
    }
    // Append first: if that fails, the old row is still there.
    MAPSQL_ASSIGN_OR_RETURN(const RowId new_id, store_->Append(row));
    for (const std::unique_ptr<TableIndex> &index : indexes_)
    {
        MAPSQL_RETURN_IF_ERROR(index->Remove(old, id));
        MAPSQL_RETURN_IF_ERROR(index->Add(row, new_id));
    }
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
    MAPSQL_RETURN_IF_ERROR(store_->Truncate());
    for (const std::unique_ptr<TableIndex> &index : indexes_)
    {
        MAPSQL_RETURN_IF_ERROR(index->Clear());
    }
    return Status::Ok();
}

namespace
{

PagerOptions PagerOptionsOf(const DatabaseOptions &options)
{
    return {options.page_size, options.cache_pages, options.checkpoint_frames};
}

} // namespace

Result<std::unique_ptr<Database>> Database::Create(std::unique_ptr<File> file,
                                                   const DatabaseOptions &options)
{
    return Create(std::move(file), nullptr, options);
}

Result<std::unique_ptr<Database>> Database::Create(std::unique_ptr<File> file,
                                                   std::unique_ptr<File> wal,
                                                   const DatabaseOptions &options)
{
    std::unique_ptr<Database> database(new Database());
    database->options_ = options;
    MAPSQL_ASSIGN_OR_RETURN(
        database->pager_, Pager::Create(std::move(file), std::move(wal), PagerOptionsOf(options)));
    database->password_iterations_ =
        options.password_iterations.value_or(kDefaultPasswordIterations);
    MAPSQL_RETURN_IF_ERROR(CheckPasswordIterations(database->password_iterations_));
    MAPSQL_RETURN_IF_ERROR(database->Bootstrap());
    return database;
}

Result<std::unique_ptr<Database>> Database::Open(std::unique_ptr<File> file,
                                                 const DatabaseOptions &options)
{
    return Open(std::move(file), nullptr, options);
}

namespace
{

// Loads an opened connection's catalog (bringing an older file up to date, in a transaction of
// its own) and checks the iteration count the options ask for.
Status CheckIterations(const Database &database, const DatabaseOptions &options)
{
    if (options.password_iterations &&
        *options.password_iterations != database.PasswordIterations())
    {
        return Status(ErrorCode::kInvalidArgument,
                      "the database hashes passwords with " +
                          std::to_string(database.PasswordIterations()) + " rounds, not " +
                          std::to_string(*options.password_iterations) +
                          "; change that with mapsqld FILE --password-iterations N");
    }
    return Status::Ok();
}

} // namespace

Result<std::unique_ptr<Database>> Database::Open(std::unique_ptr<File> file,
                                                 std::unique_ptr<File> wal,
                                                 const DatabaseOptions &options)
{
    std::unique_ptr<Database> database(new Database());
    database->options_ = options;
    MAPSQL_ASSIGN_OR_RETURN(database->pager_,
                            Pager::Open(std::move(file), std::move(wal), PagerOptionsOf(options)));
    // A file from before settings existed takes the given count, or the default.
    database->password_iterations_ =
        options.password_iterations.value_or(kDefaultPasswordIterations);
    MAPSQL_RETURN_IF_ERROR(database->Load());
    MAPSQL_RETURN_IF_ERROR(database->Commit()); // what bringing an older file up to date changed
    MAPSQL_RETURN_IF_ERROR(CheckIterations(*database, options));
    return database;
}

Result<std::unique_ptr<Database>> Database::OpenPath(const std::string &path,
                                                     const DatabaseOptions &options)
{
    MAPSQL_ASSIGN_OR_RETURN(
        std::shared_ptr<PageStore> store,
        PageStore::OpenPath(path, options.page_size, {options.checkpoint_frames}));
    std::unique_ptr<Database> database(new Database());
    database->options_ = options;
    MAPSQL_ASSIGN_OR_RETURN(database->pager_,
                            Pager::Connect(std::move(store), PagerOptionsOf(options)));
    database->password_iterations_ =
        options.password_iterations.value_or(kDefaultPasswordIterations);
    if (!database->pager_->Root(kTablesSlot).IsValid() && database->pager_->PageCount() == 1)
    {
        // A file just made: give it its catalog.
        MAPSQL_RETURN_IF_ERROR(CheckPasswordIterations(database->password_iterations_));
        MAPSQL_RETURN_IF_ERROR(database->Bootstrap());
        return database;
    }
    MAPSQL_RETURN_IF_ERROR(database->Load());
    MAPSQL_RETURN_IF_ERROR(database->Commit());
    MAPSQL_RETURN_IF_ERROR(CheckIterations(*database, options));
    return database;
}

Result<std::unique_ptr<Database>> Database::InMemory(const DatabaseOptions &options)
{
    return Create(std::make_unique<MemoryFile>(), std::make_unique<MemoryFile>(), options);
}

Result<std::unique_ptr<Database>> Database::Connect(const DatabaseOptions &options) const
{
    std::unique_ptr<Database> database(new Database());
    database->options_ = options_;
    database->options_.cache_pages = options.cache_pages;
    database->options_.threads = options.threads;
    MAPSQL_ASSIGN_OR_RETURN(database->pager_,
                            Pager::Connect(pager_->Store(), PagerOptionsOf(database->options_)));
    database->password_iterations_ = password_iterations_;
    MAPSQL_RETURN_IF_ERROR(database->Load());
    MAPSQL_RETURN_IF_ERROR(database->Commit());
    return database;
}

std::size_t Database::ScanThreads() const noexcept
{
    if (options_.threads != 0)
    {
        return options_.threads;
    }
    // Asked once: glibc reads /sys for it on every call, which a lookup ran into per statement.
    static const std::size_t cores = std::max(1u, std::thread::hardware_concurrency());
    return cores;
}

Database::~Database()
{
    if (pager_ != nullptr)
    {
        static_cast<void>(pager_->Commit());
    }
}

// ----- Transactions ------------------------------------------------------------------------

Status Database::Begin()
{
    MAPSQL_ASSIGN_OR_RETURN(const bool changed, pager_->Begin());
    if (!changed)
    {
        return Status::Ok();
    }
    // Another connection committed. Only a change to the catalog (the schema counter moved)
    // needs it loaded again, which also makes kept plans again; otherwise the tables read what
    // the commits changed.
    const std::optional<std::vector<PageId>> pages = pager_->TakeChangedPages();
    const bool broken = std::any_of(by_name_.begin(), by_name_.end(), [](const auto &entry)
                                    { return entry.second->Store().Broken(); });
    if (!pages || broken || pager_->SchemaCounter() != loaded_schema_counter_)
    {
        return Reload(); // a store a failed change left unreliable is made again too
    }
    return RefreshTables(*pages);
}

Status Database::RefreshTables(std::span<const PageId> changed)
{
    for (const auto &[name, table] : by_name_)
    {
        TableStore &store = table->Store();
        MAPSQL_RETURN_IF_ERROR(
            store.Refresh(std::binary_search(changed.begin(), changed.end(), store.Root())));
        for (const std::unique_ptr<TableIndex> &index : table->Indexes())
        {
            MAPSQL_RETURN_IF_ERROR(index->Refresh(changed));
        }
    }
    return Status::Ok();
}

void Database::MarkCatalogStores() noexcept
{
    for (TableStore *store : {tables_.get(), columns_.get(), constraints_.get(), views_.get(),
                              routines_.get(), users_.get(), settings_.get(), index_store_.get(),
                              roles_.get(), members_.get(), grants_.get(), owners_.get()})
    {
        if (store != nullptr)
        {
            store->MarkCatalog();
        }
    }
}

Status Database::Load()
{
    MAPSQL_RETURN_IF_ERROR(LoadCatalog());
    MarkCatalogStores();
    loaded_schema_counter_ = pager_->SchemaCounter();
    return Status::Ok();
}

Status Database::Commit()
{
    return pager_->Commit();
}

Status Database::Rollback()
{
    if (!pager_->Rollback())
    {
        return Status::Ok();
    }
    // Reloading reads in a transaction of its own, which must end too: the next statement
    // starts from the latest commit, not from the snapshot the reload read.
    Status reloaded = Reload();
    pager_->Rollback();
    return reloaded;
}

Result<std::size_t> Database::Savepoint()
{
    MAPSQL_RETURN_IF_ERROR(Begin());
    return pager_->Savepoint();
}

Status Database::RollbackTo(std::size_t savepoint)
{
    Result<bool> undone = pager_->RollbackTo(savepoint);
    if (!undone.IsOk())
    {
        // The whole transaction was rolled back instead; the reload's own transaction ends too.
        static_cast<void>(Reload());
        pager_->Rollback();
        return undone.GetStatus();
    }
    return *undone ? Reload() : Status::Ok();
}

void Database::Release(std::size_t savepoint)
{
    pager_->Release(savepoint);
}

Status Database::Reload()
{
    ++schema_version_; // kept plans point at what goes now (no change to the file, though)
    MAPSQL_RETURN_IF_ERROR(pager_->Begin().GetStatus());
    by_name_.clear();
    tables_.reset();
    columns_.reset();
    constraints_.reset();
    views_.reset();
    views_by_name_.clear();
    routines_.reset();
    routines_by_name_.clear();
    users_.reset();
    users_by_name_.clear();
    index_store_.reset();
    settings_.reset();
    settings_by_name_.clear();
    next_id_ = 1;
    return Load();
}

Status Database::RewriteCatalog()
{
    SchemaChanged();
    const std::pair<std::size_t, TableStore *> stores[] = {
        {kTablesSlot, tables_.get()},
        {kColumnsSlot, columns_.get()},
        {kConstraintsSlot, constraints_.get()},
        {kViewsSlot, views_.get()},
        {kRoutinesSlot, routines_.get()},
        {kUsersSlot, users_.get()},
        {kSettingsSlot, settings_.get()},
        {kIndexesSlot, index_store_.get()},
        {kRolesSlot, roles_.get()},
        {kMembersSlot, members_.get()},
        {kGrantsSlot, grants_.get()},
        {kOwnersSlot, owners_.get()},
    };
    for (const auto &[slot, store] : stores)
    {
        if (store == nullptr)
        {
            continue;
        }
        MAPSQL_ASSIGN_OR_RETURN(
            std::unique_ptr<TableStore> copy,
            TableStore::Create(*pager_, store->Types(), store->GetLayout(), RecordVersion::kWide));
        copy->MarkCatalog();
        MAPSQL_RETURN_IF_ERROR(store->Scan(AllColumns(store->Types().size()),
                                           [&](RowId, std::span<const Value> row)
                                           { return copy->Append(row).GetStatus(); }));
        MAPSQL_RETURN_IF_ERROR(store->Drop());
        pager_->SetRoot(slot, copy->Root());
    }
    // The rows have new IDs, which the catalog in memory keeps.
    return Reload();
}

Status Database::Bootstrap()
{
    MAPSQL_ASSIGN_OR_RETURN(
        tables_, TableStore::Create(*pager_, TablesTypes(), RowLayout(4), RecordVersion::kWide));
    MAPSQL_ASSIGN_OR_RETURN(
        columns_, TableStore::Create(*pager_, ColumnsTypes(), RowLayout(6), RecordVersion::kWide));
    MAPSQL_ASSIGN_OR_RETURN(constraints_,
                            TableStore::Create(*pager_, ConstraintsTypes(),
                                               RowLayout(kConstraintFields), RecordVersion::kWide));
    pager_->SetRoot(kTablesSlot, tables_->Root());
    pager_->SetRoot(kColumnsSlot, columns_->Root());
    pager_->SetRoot(kConstraintsSlot, constraints_->Root());
    MAPSQL_ASSIGN_OR_RETURN(
        views_, TableStore::Create(*pager_, ViewsTypes(), RowLayout(3), RecordVersion::kWide));
    pager_->SetRoot(kViewsSlot, views_->Root());
    MAPSQL_ASSIGN_OR_RETURN(routines_, TableStore::Create(*pager_, RoutinesTypes(), RowLayout(5),
                                                          RecordVersion::kWide));
    pager_->SetRoot(kRoutinesSlot, routines_->Root());
    MAPSQL_ASSIGN_OR_RETURN(
        users_,
        TableStore::Create(*pager_, UsersTypes(), RowLayout(kUserFields), RecordVersion::kWide));
    pager_->SetRoot(kUsersSlot, users_->Root());
    MAPSQL_ASSIGN_OR_RETURN(settings_, TableStore::Create(*pager_, SettingsTypes(), RowLayout(2),
                                                          RecordVersion::kWide));
    pager_->SetRoot(kSettingsSlot, settings_->Root());
    MAPSQL_RETURN_IF_ERROR(
        SetSetting(std::string(kPasswordIterationsSetting), std::to_string(password_iterations_)));
    MAPSQL_RETURN_IF_ERROR(
        SetSetting(std::string(kCatalogVersionSetting), std::to_string(kCatalogVersion)));
    MAPSQL_ASSIGN_OR_RETURN(
        index_store_,
        TableStore::Create(*pager_, IndexesTypes(), RowLayout(kIndexFields), RecordVersion::kWide));
    pager_->SetRoot(kIndexesSlot, index_store_->Root());
    MAPSQL_RETURN_IF_ERROR(LoadAccess());
    MarkCatalogStores();
    MAPSQL_RETURN_IF_ERROR(pager_->Flush());
    loaded_schema_counter_ = pager_->SchemaCounter();
    return Status::Ok();
}

Status Database::LoadCatalog()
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
                                                                 RowLayout(kConstraintFields),
                                                                 RecordVersion::kWide));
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
        MAPSQL_ASSIGN_OR_RETURN(
            views_, TableStore::Create(*pager_, ViewsTypes(), RowLayout(3), RecordVersion::kWide));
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
        MAPSQL_ASSIGN_OR_RETURN(routines_, TableStore::Create(*pager_, RoutinesTypes(),
                                                              RowLayout(5), RecordVersion::kWide));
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
        MAPSQL_ASSIGN_OR_RETURN(settings_, TableStore::Create(*pager_, SettingsTypes(),
                                                              RowLayout(2), RecordVersion::kWide));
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
                                TableStore::Create(*pager_, UsersTypes(), RowLayout(kUserFields),
                                                   RecordVersion::kWide));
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
    MAPSQL_RETURN_IF_ERROR(tables_->Scan(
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
        }));
    MAPSQL_RETURN_IF_ERROR(LoadIndexes());
    return LoadAccess();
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
    SchemaChanged();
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
    // The layout map's indexes are made with the table, but kept in mapsql_indexes, not the map.
    std::vector<IndexSchema> listed;
    if (layout.indexes)
    {
        MAPSQL_ASSIGN_OR_RETURN(listed,
                                SchemasOf(*table, table->name_, table->columns_, *layout.indexes));
        layout.indexes.reset();
    }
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
    MAPSQL_RETURN_IF_ERROR(IndexConstraints(*created));
    for (IndexSchema &index : listed)
    {
        MAPSQL_RETURN_IF_ERROR(CreateIndex(created->name_, std::move(index)));
    }
    return created;
}

Status Database::DropTable(std::string_view name)
{
    SchemaChanged();
    MAPSQL_RETURN_IF_ERROR(ForgetObject(OwnedKind::kTable, name));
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
    MAPSQL_RETURN_IF_ERROR(DropIndexes(table));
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
    SchemaChanged();
    Table *table = FindTable(name);
    if (table == nullptr)
    {
        return Status(ErrorCode::kNotFound, "there is no table " + std::string(name));
    }
    if (layout.encodings.size() != table->columns_.size())
    {
        return Status(ErrorCode::kInvalidArgument, "the layout doesn't match the table's columns");
    }
    std::vector<IndexSchema> secondary = SecondaryIndexes(*table);
    if (layout.indexes)
    {
        MAPSQL_ASSIGN_OR_RETURN(secondary,
                                SchemasOf(*table, table->name_, table->columns_, *layout.indexes));
        layout.indexes.reset();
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
    // The rows have new IDs (and maybe new row groups): every index is built again.
    Result<std::vector<std::unique_ptr<TableIndex>>> indexes = PrepareIndexes(
        *table, table->columns_, table->constraints_, std::move(secondary), *rewritten);
    if (!indexes.IsOk())
    {
        static_cast<void>(rewritten->Drop());
        return indexes.GetStatus();
    }
    std::unique_ptr<TableStore> old = std::exchange(table->store_, std::move(rewritten));
    MAPSQL_RETURN_IF_ERROR(tables_->Delete(table->catalog_row_));
    const std::vector<Value> row = {
        Value::BigInt(static_cast<std::int64_t>(table->id_)), Value::Text(table->name_),
        Value::BigInt(table->store_->Root().Value()),
        Value::Text(LayoutToJsonText(table->GetLayout(), table->ColumnNames(), false))};
    MAPSQL_ASSIGN_OR_RETURN(table->catalog_row_, tables_->Append(row));
    MAPSQL_RETURN_IF_ERROR(InstallIndexes(*table, std::move(*indexes)));
    return old->Drop();
}

Result<std::string> Database::LayoutJson(std::string_view name, bool pretty) const
{
    const Table *table = FindTable(name);
    if (table == nullptr)
    {
        return Status(ErrorCode::kNotFound, "there is no table " + std::string(name));
    }
    Layout layout = table->GetLayout();
    layout.indexes = LayoutIndexes(*table);
    return LayoutToJsonText(layout, table->ColumnNames(), pretty);
}

std::vector<LayoutIndex> Database::LayoutIndexes(const Table &table)
{
    std::vector<LayoutIndex> indexes;
    for (const std::unique_ptr<TableIndex> &index : table.indexes_)
    {
        const IndexSchema &schema = index->Schema();
        if (!schema.constraint.empty())
        {
            continue;
        }
        LayoutIndex listed{schema.name,
                           std::string(IndexKindName(schema.kind)),
                           schema.unique,
                           schema.columns,
                           {}};
        for (std::size_t i = 0; i < schema.columns.size(); ++i)
        {
            if (i < schema.descending.size() && schema.descending[i])
            {
                listed.descending.push_back(schema.columns[i]);
            }
        }
        indexes.push_back(std::move(listed));
    }
    return indexes;
}

Result<std::vector<IndexSchema>> Database::SchemasOf(const Table &table, const std::string &name,
                                                     const std::vector<ColumnSchema> &columns,
                                                     const std::vector<LayoutIndex> &indexes) const
{
    std::vector<IndexSchema> schemas;
    std::set<std::string> taken;
    for (const LayoutIndex &listed : indexes)
    {
        std::string index_name = listed.name;
        if (index_name.empty())
        {
            std::string base = name;
            for (const std::uint32_t column : listed.columns)
            {
                base += "_" + columns[column].name;
            }
            base += "_idx";
            index_name = base;
            for (int n = 1;; ++n)
            {
                const auto [owner, index] = FindIndex(index_name);
                if (!taken.contains(index_name) && (index == nullptr || owner == &table))
                {
                    break;
                }
                index_name = base + std::to_string(n);
            }
        }
        else if (const auto [owner, index] = FindIndex(index_name);
                 index != nullptr && owner != &table)
        {
            return Status(ErrorCode::kAlreadyExists, "the index " + index_name + " already exists");
        }
        taken.insert(index_name);
        IndexSchema schema{index_name,
                           *IndexKindFromName(listed.kind),
                           listed.unique,
                           listed.columns,
                           std::vector<bool>(listed.columns.size(), false),
                           {}};
        for (std::size_t i = 0; i < listed.columns.size(); ++i)
        {
            schema.descending[i] =
                std::ranges::find(listed.descending, listed.columns[i]) != listed.descending.end();
        }
        schemas.push_back(std::move(schema));
    }
    return schemas;
}

Status Database::RewriteTable(std::string_view name, std::vector<ColumnSchema> columns,
                              std::vector<ConstraintSchema> constraints,
                              std::vector<ColumnSource> sources, const Converter &convert)
{
    SchemaChanged();
    // Column grants follow renamed columns and lose dropped ones.
    if (const Table *table = FindTable(name); table != nullptr)
    {
        std::map<std::string, std::string, std::less<>> renamed;
        for (std::size_t i = 0; i < sources.size() && i < columns.size(); ++i)
        {
            if (sources[i].from && *sources[i].from < table->Columns().size())
            {
                renamed[table->Columns()[*sources[i].from].name] = columns[i].name;
            }
        }
        MAPSQL_RETURN_IF_ERROR(RenameGrantColumns(name, renamed));
    }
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
    // The other indexes follow their columns; one whose column goes must be dropped first.
    std::vector<IndexSchema> secondary;
    for (const std::unique_ptr<TableIndex> &index : table->indexes_)
    {
        if (!index->Schema().constraint.empty())
        {
            continue;
        }
        IndexSchema schema = index->Schema();
        for (std::uint32_t &column : schema.columns)
        {
            const auto to = moved.find(column);
            if (to == moved.end())
            {
                return Status(ErrorCode::kConstraintViolation,
                              "the index " + schema.name + " uses the column " +
                                  table->columns_[column].name + "; drop the index first");
            }
            column = to->second;
        }
        secondary.push_back(std::move(schema));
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
    Result<std::vector<std::unique_ptr<TableIndex>>> indexes =
        PrepareIndexes(*table, columns, constraints, std::move(secondary), *rewritten);
    if (!indexes.IsOk())
    {
        static_cast<void>(rewritten->Drop());
        return indexes.GetStatus();
    }
    MAPSQL_RETURN_IF_ERROR(RemoveFromCatalog(*table));
    std::unique_ptr<TableStore> old = std::exchange(table->store_, std::move(rewritten));
    table->columns_ = std::move(columns);
    table->constraints_ = std::move(constraints);
    MAPSQL_RETURN_IF_ERROR(AddToCatalog(*table));
    MAPSQL_RETURN_IF_ERROR(InstallIndexes(*table, std::move(*indexes)));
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
    SchemaChanged();
    MAPSQL_RETURN_IF_ERROR(RenameObject(name, new_name));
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
    SchemaChanged();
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
    SchemaChanged();
    MAPSQL_RETURN_IF_ERROR(ForgetObject(OwnedKind::kTable, name));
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
    SchemaChanged();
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
    SchemaChanged();
    MAPSQL_RETURN_IF_ERROR(ForgetObject(OwnedKind::kRoutine, name));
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
    if (IsRole(user.name))
    {
        return Status(ErrorCode::kAlreadyExists, "a role is called " + user.name);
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
    MAPSQL_RETURN_IF_ERROR(ForgetGrantee(name));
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

std::optional<std::string> Database::GetSetting(std::string_view name) const
{
    const auto setting = settings_by_name_.find(name);
    if (setting == settings_by_name_.end())
    {
        return std::nullopt;
    }
    return setting->second.first;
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

// ----- Indexes ----------------------------------------------------------------------------------

Status Database::LoadIndexes()
{
    std::map<std::uint64_t, Table *> by_id;
    for (const auto &[name, table] : by_name_)
    {
        by_id[table->id_] = table.get();
    }
    if (const PageId root = pager_->Root(kIndexesSlot); root.IsValid())
    {
        MAPSQL_ASSIGN_OR_RETURN(
            index_store_, TableStore::Open(*pager_, root, IndexesTypes(), RowLayout(kIndexFields)));
        // Read the rows first, then open the indexes, so no page of the catalog stays pinned.
        std::vector<std::pair<RowId, std::vector<Value>>> rows;
        MAPSQL_RETURN_IF_ERROR(index_store_->Scan(
            AllColumns(kIndexFields),
            [&](RowId row, std::span<const Value> values)
            {
                rows.emplace_back(row, std::vector<Value>(values.begin(), values.end()));
                return Status::Ok();
            }));
        for (const auto &[row, values] : rows)
        {
            for (const Value &value : values)
            {
                if (value.IsNull())
                {
                    return DamagedFile("the catalog has an index with missing fields");
                }
            }
            const auto text = [&](std::size_t i) { return std::string(values[i].GetBytes()); };
            const auto found = by_id.find(static_cast<std::uint64_t>(values[1].GetInteger()));
            const std::optional<IndexKind> kind = IndexKindFromName(text(2));
            const std::optional<std::vector<std::uint32_t>> columns = ParsePositions(text(4));
            const std::optional<std::vector<std::uint32_t>> descending = ParsePositions(text(5));
            if (found == by_id.end() || !kind || !columns || !descending || columns->empty())
            {
                return DamagedFile("the catalog's entry for the index " + text(0) +
                                   " is inconsistent");
            }
            Table &table = *found->second;
            IndexSchema schema{text(0),
                               *kind,
                               values[3].GetBoolean(),
                               *columns,
                               std::vector<bool>(columns->size(), false),
                               text(6)};
            for (const std::uint32_t column : *columns)
            {
                if (column >= table.columns_.size())
                {
                    return DamagedFile("the index " + schema.name +
                                       " has a column its table lacks");
                }
            }
            for (const std::uint32_t position : *descending)
            {
                if (position >= columns->size())
                {
                    return DamagedFile("the catalog's entry for the index " + schema.name +
                                       " is inconsistent");
                }
                schema.descending[position] = true;
            }
            MAPSQL_ASSIGN_OR_RETURN(
                std::unique_ptr<TableIndex> index,
                TableIndex::Open(*pager_, std::move(schema), table.ColumnTypes(),
                                 table.GetLayout().row_group_size,
                                 PageId(static_cast<std::uint32_t>(values[7].GetInteger()))));
            table.indexes_.push_back(std::move(index));
            table.index_rows_.push_back(row);
        }
    }
    else
    {
        MAPSQL_ASSIGN_OR_RETURN(index_store_,
                                TableStore::Create(*pager_, IndexesTypes(), RowLayout(kIndexFields),
                                                   RecordVersion::kWide));
        pager_->SetRoot(kIndexesSlot, index_store_->Root());
    }
    // A file from before Part 8 has no indexes for its keys yet: build them now.
    for (const auto &[name, table] : by_name_)
    {
        MAPSQL_RETURN_IF_ERROR(IndexConstraints(*table));
    }
    return Status::Ok();
}

// ----- Stopping a statement ------------------------------------------------------------------

namespace
{

std::string DescribeTimeLimit(std::chrono::milliseconds limit)
{
    const auto count = limit.count();
    return count % 1000 == 0 ? std::to_string(count / 1000) + " s" : std::to_string(count) + " ms";
}

} // namespace

Database::RunningStatement::RunningStatement(Database &database) noexcept : database_(database)
{
    if (database_.running_depth_++ > 0)
    {
        return;
    }
    database_.interrupted_.store(false, std::memory_order_relaxed);
    const std::chrono::milliseconds limit = database_.options_.statement_timeout;
    database_.has_deadline_ = limit.count() > 0;
    if (database_.has_deadline_)
    {
        database_.deadline_ = std::chrono::steady_clock::now() + limit;
    }
}

Database::RunningStatement::~RunningStatement()
{
    if (--database_.running_depth_ == 0)
    {
        database_.has_deadline_ = false;
        database_.interrupted_.store(false, std::memory_order_relaxed);
    }
}

Status Database::CheckRunningSlowly() const
{
    if (interrupted_.load(std::memory_order_relaxed))
    {
        return Status(ErrorCode::kInterrupted, "the statement was interrupted");
    }
    if (has_deadline_ && std::chrono::steady_clock::now() >= deadline_)
    {
        return Status(ErrorCode::kInterrupted,
                      "the statement ran longer than its time limit of " +
                          DescribeTimeLimit(options_.statement_timeout) +
                          "; make it do less, or raise the limit (statement_timeout)");
    }
    return Status::Ok();
}

Result<std::unique_ptr<TableIndex>> Database::BuildIndex(const std::string &table,
                                                         const std::vector<ColumnSchema> &columns,
                                                         TableStore &store, IndexSchema schema,
                                                         bool check_unique)
{
    MAPSQL_ASSIGN_OR_RETURN(
        std::unique_ptr<TableIndex> index,
        TableIndex::Create(*pager_, schema, store.Types(), store.GetLayout().row_group_size));
    // Only the key's columns are read, into a row as wide as the table's.
    std::vector<std::uint32_t> read = schema.columns;
    std::sort(read.begin(), read.end());
    read.erase(std::unique(read.begin(), read.end()), read.end());
    std::vector<Value> row(columns.size());
    // A B+tree's entries go in sorted, a slice of the table at a time: in key order each one
    // is appended to the last leaf without a search (BTree::Insert), and the leaves end three
    // quarters full; in the table's order they would land anywhere in the tree.
    auto *const tree = dyn_cast<BTreeIndex>(index.get());
    constexpr std::size_t kSliceBytes = std::size_t{512} << 20;
    std::string entries;
    // Each entry's first bytes as a number (most comparisons stop there), where it starts and
    // its size.
    struct Entry
    {
        std::uint64_t prefix;
        std::size_t at;
        std::uint32_t size;
    };
    std::vector<Entry> slice;
    std::string entry;
    const auto add_slice = [&]() -> Status
    {
        const auto view = [&](const Entry &at)
        { return std::string_view(entries).substr(at.at, at.size); };
        std::sort(slice.begin(), slice.end(), [&](const Entry &a, const Entry &b)
                  { return a.prefix != b.prefix ? a.prefix < b.prefix : view(a) < view(b); });
        for (const Entry &at : slice)
        {
            const std::string_view sorted = view(at);
            MAPSQL_RETURN_IF_ERROR(tree->AddEntry(
                sorted,
                RowId(LoadBe<std::uint64_t>(reinterpret_cast<const std::byte *>(sorted.data()) +
                                            sorted.size() - 8))));
        }
        entries.clear();
        slice.clear();
        return Status::Ok();
    };
    std::set<std::string> keys;
    const Status built = [&]() -> Status
    {
        const Status scanned = store.Scan(
            read,
            [&](RowId id, std::span<const Value> values) -> Status
            {
                for (std::size_t k = 0; k < read.size(); ++k)
                {
                    row[read[k]] = values[k];
                }
                if (tree == nullptr)
                {
                    MAPSQL_RETURN_IF_ERROR(index->CheckKey(row));
                }
                else
                {
                    entry.clear();
                    index->AppendKeyOf(row, entry);
                    if (entry.size() > index->MaxKeySize())
                    {
                        return index->CheckKey(row); // the error that says so
                    }
                }
                if (check_unique && schema.unique)
                {
                    // NULLs never collide, as in a UNIQUE constraint.
                    const bool has_null =
                        std::any_of(schema.columns.begin(), schema.columns.end(),
                                    [&](std::uint32_t column) { return row[column].IsNull(); });
                    if (!has_null && !keys.insert(index->KeyOf(row)).second)
                    {
                        return Status(ErrorCode::kConstraintViolation,
                                      "the UNIQUE index " + schema.name +
                                          " can't be made: two rows of " + table + " have " +
                                          DescribeIndexKey(columns, schema, row));
                    }
                }
                if (tree == nullptr)
                {
                    return index->Add(row, id);
                }
                AppendKeyRowId(entry, id.Value());
                std::array<std::byte, 8> first{};
                std::memcpy(first.data(), entry.data(), std::min(entry.size(), first.size()));
                slice.push_back({LoadBe<std::uint64_t>(first.data()), entries.size(),
                                 static_cast<std::uint32_t>(entry.size())});
                entries += entry;
                if (entries.size() + slice.size() * sizeof(slice[0]) >= kSliceBytes)
                {
                    return add_slice();
                }
                return Status::Ok();
            });
        if (!scanned.IsOk() || tree == nullptr)
        {
            return scanned;
        }
        return add_slice();
    }();
    if (!built.IsOk())
    {
        static_cast<void>(index->Drop());
        return built;
    }
    return index;
}

Status Database::AddIndexToCatalog(Table &table, std::size_t index)
{
    MAPSQL_ASSIGN_OR_RETURN(const RowId row,
                            index_store_->Append(IndexRow(table.id_, *table.indexes_[index])));
    if (index < table.index_rows_.size())
    {
        table.index_rows_[index] = row;
    }
    else
    {
        table.index_rows_.push_back(row);
    }
    return Status::Ok();
}

Status Database::IndexConstraints(Table &table)
{
    SchemaChanged();
    for (const ConstraintSchema &constraint : table.constraints_)
    {
        if ((constraint.kind != ConstraintKind::kPrimaryKey &&
             constraint.kind != ConstraintKind::kUnique) ||
            table.ConstraintIndex(constraint.name) != nullptr)
        {
            continue;
        }
        IndexSchema schema{FreeIndexName(constraint.name),
                           IndexKind::kBTree,
                           true,
                           constraint.columns,
                           std::vector<bool>(constraint.columns.size(), false),
                           constraint.name};
        MAPSQL_ASSIGN_OR_RETURN(
            std::unique_ptr<TableIndex> index,
            BuildIndex(table.name_, table.columns_, *table.store_, std::move(schema), false));
        table.indexes_.push_back(std::move(index));
        MAPSQL_RETURN_IF_ERROR(AddIndexToCatalog(table, table.indexes_.size() - 1));
    }
    return Status::Ok();
}

Status Database::DropIndexes(Table &table)
{
    SchemaChanged();
    for (std::size_t i = 0; i < table.indexes_.size(); ++i)
    {
        MAPSQL_RETURN_IF_ERROR(table.indexes_[i]->Drop());
        MAPSQL_RETURN_IF_ERROR(index_store_->Delete(table.index_rows_[i]));
    }
    table.indexes_.clear();
    table.index_rows_.clear();
    return Status::Ok();
}

std::vector<IndexSchema> Database::SecondaryIndexes(const Table &table)
{
    std::vector<IndexSchema> secondary;
    for (const std::unique_ptr<TableIndex> &index : table.indexes_)
    {
        if (index->Schema().constraint.empty())
        {
            secondary.push_back(index->Schema());
        }
    }
    return secondary;
}

Result<std::vector<std::unique_ptr<TableIndex>>>
Database::PrepareIndexes(const Table &table, const std::vector<ColumnSchema> &columns,
                         const std::vector<ConstraintSchema> &constraints,
                         std::vector<IndexSchema> secondary, TableStore &store)
{
    // Names the new indexes may not take: other tables' indexes', and each other's.
    std::set<std::string> taken;
    for (const IndexSchema &schema : secondary)
    {
        taken.insert(schema.name);
    }
    const auto free = [&](const std::string &base)
    {
        const auto usable = [&](const std::string &name)
        {
            const auto [owner, index] = FindIndex(name);
            return !taken.contains(name) && (index == nullptr || owner == &table);
        };
        std::string name = base;
        for (int n = 1; !usable(name); ++n)
        {
            name = base + std::to_string(n);
        }
        taken.insert(name);
        return name;
    };
    std::vector<IndexSchema> schemas;
    for (const ConstraintSchema &constraint : constraints)
    {
        if (constraint.kind != ConstraintKind::kPrimaryKey &&
            constraint.kind != ConstraintKind::kUnique)
        {
            continue;
        }
        const TableIndex *existing = table.ConstraintIndex(constraint.name);
        schemas.push_back(
            IndexSchema{existing != nullptr && !taken.contains(existing->Schema().name)
                            ? *taken.insert(existing->Schema().name).first
                            : free(constraint.name),
                        IndexKind::kBTree, true, constraint.columns,
                        std::vector<bool>(constraint.columns.size(), false), constraint.name});
    }
    const std::size_t constraint_indexes = schemas.size();
    for (IndexSchema &schema : secondary)
    {
        schemas.push_back(std::move(schema));
    }
    std::vector<std::unique_ptr<TableIndex>> built;
    for (std::size_t i = 0; i < schemas.size(); ++i)
    {
        Result<std::unique_ptr<TableIndex>> index =
            BuildIndex(table.name_, columns, store, std::move(schemas[i]), i >= constraint_indexes);
        if (!index.IsOk())
        {
            for (const std::unique_ptr<TableIndex> &done : built)
            {
                static_cast<void>(done->Drop());
            }
            return index.GetStatus();
        }
        built.push_back(std::move(*index));
    }
    return built;
}

Status Database::InstallIndexes(Table &table, std::vector<std::unique_ptr<TableIndex>> indexes)
{
    SchemaChanged();
    MAPSQL_RETURN_IF_ERROR(DropIndexes(table));
    table.indexes_ = std::move(indexes);
    for (std::size_t i = 0; i < table.indexes_.size(); ++i)
    {
        MAPSQL_RETURN_IF_ERROR(AddIndexToCatalog(table, i));
    }
    return Status::Ok();
}

Status Database::CreateIndex(std::string_view table_name, IndexSchema index)
{
    SchemaChanged();
    Table *table = FindTable(table_name);
    if (table == nullptr)
    {
        return Status(ErrorCode::kNotFound, "there is no table " + std::string(table_name));
    }
    const auto invalid = [](std::string message)
    { return Status(ErrorCode::kInvalidArgument, std::move(message)); };
    if (index.name.empty())
    {
        return invalid("an index needs a name");
    }
    if (FindIndex(index.name).second != nullptr)
    {
        return Status(ErrorCode::kAlreadyExists, "the index " + index.name + " already exists");
    }
    if (index.columns.empty())
    {
        return invalid("an index needs at least one column");
    }
    std::set<std::uint32_t> seen;
    for (const std::uint32_t column : index.columns)
    {
        if (column >= table->columns_.size())
        {
            return invalid("the table " + table->name_ + " has no column " +
                           std::to_string(column));
        }
        if (!seen.insert(column).second)
        {
            return invalid("the column " + table->columns_[column].name +
                           " appears twice in the index " + index.name);
        }
    }
    if (index.descending.empty())
    {
        index.descending.assign(index.columns.size(), false);
    }
    if (index.descending.size() != index.columns.size())
    {
        return invalid("the index " + index.name + " needs an order for each column");
    }
    if (index.kind == IndexKind::kZoneMap && index.unique)
    {
        return invalid("a zone map can't be UNIQUE");
    }
    if (index.kind != IndexKind::kBTree &&
        std::find(index.descending.begin(), index.descending.end(), true) != index.descending.end())
    {
        return invalid("only a B+tree index has an order (ASC or DESC)");
    }
    index.constraint.clear();
    MAPSQL_ASSIGN_OR_RETURN(
        std::unique_ptr<TableIndex> built,
        BuildIndex(table->name_, table->columns_, *table->store_, std::move(index), true));
    table->indexes_.push_back(std::move(built));
    return AddIndexToCatalog(*table, table->indexes_.size() - 1);
}

Status Database::DropIndex(std::string_view name)
{
    SchemaChanged();
    const auto [table, index] = FindIndex(name);
    if (index == nullptr)
    {
        return Status(ErrorCode::kNotFound, "there is no index " + std::string(name));
    }
    if (!index->Schema().constraint.empty())
    {
        return Status(ErrorCode::kConstraintViolation,
                      "the index " + std::string(name) + " belongs to the constraint " +
                          index->Schema().constraint + " of " + table->name_ +
                          "; it goes when the constraint does");
    }
    for (std::size_t i = 0; i < table->indexes_.size(); ++i)
    {
        if (table->indexes_[i].get() == index)
        {
            MAPSQL_RETURN_IF_ERROR(index->Drop());
            MAPSQL_RETURN_IF_ERROR(index_store_->Delete(table->index_rows_[i]));
            table->indexes_.erase(table->indexes_.begin() + static_cast<std::ptrdiff_t>(i));
            table->index_rows_.erase(table->index_rows_.begin() + static_cast<std::ptrdiff_t>(i));
            break;
        }
    }
    return Status::Ok();
}

std::pair<Table *, TableIndex *> Database::FindIndex(std::string_view name) const
{
    for (const auto &[table_name, table] : by_name_)
    {
        if (TableIndex *index = table->FindIndex(name))
        {
            return {table.get(), index};
        }
    }
    return {nullptr, nullptr};
}

std::string Database::FreeIndexName(const std::string &base) const
{
    if (FindIndex(base).second == nullptr)
    {
        return base;
    }
    for (int n = 1;; ++n)
    {
        std::string name = base + std::to_string(n);
        if (FindIndex(name).second == nullptr)
        {
            return name;
        }
    }
}

// ----- Access control ------------------------------------------------------------------------

namespace
{

constexpr std::size_t kGrantFields = 5;

std::vector<LogicalType> TextTypes(std::size_t count)
{
    return std::vector<LogicalType>(count, LogicalType::Text());
}

std::vector<LogicalType> GrantTypes()
{
    return {LogicalType::Text(), LogicalType::Text(), LogicalType::Text(), LogicalType::Text(),
            LogicalType::Boolean()};
}

std::optional<Privilege> PrivilegeFromName(std::string_view name)
{
    for (int i = 0; i <= static_cast<int>(Privilege::kCreate); ++i)
    {
        const auto privilege = static_cast<Privilege>(i);
        if (PrivilegeName(privilege) == name)
        {
            return privilege;
        }
    }
    return std::nullopt;
}

std::string_view OwnedKindName(OwnedKind kind) noexcept
{
    switch (kind)
    {
    case OwnedKind::kTable:
        return "table";
    case OwnedKind::kRoutine:
        return "routine";
    }
    return "table";
}

std::string JoinNames(const std::vector<std::string> &names)
{
    std::string joined;
    for (const std::string &name : names)
    {
        joined += (joined.empty() ? "" : std::string(1, kNameSeparator)) + name;
    }
    return joined;
}

std::vector<std::string> SplitNames(std::string_view joined)
{
    std::vector<std::string> names;
    for (std::size_t start = 0; start < joined.size();)
    {
        const std::size_t end = std::min(joined.find(kNameSeparator, start), joined.size());
        names.emplace_back(joined.substr(start, end - start));
        start = end + 1;
    }
    return names;
}

std::vector<Value> GrantRow(const GrantSchema &grant)
{
    return {Value::Text(grant.grantee), Value::Text(grant.object),
            Value::Text(std::string(PrivilegeName(grant.privilege))),
            Value::Text(JoinNames(grant.columns)), Value::Boolean(grant.grantable)};
}

// Opens a system table of `types`, or makes it in an older file that lacks it.
Result<std::unique_ptr<TableStore>> OpenSystemTable(Pager &pager, std::size_t slot,
                                                    std::vector<LogicalType> types)
{
    const std::size_t width = types.size();
    if (const PageId root = pager.Root(slot); root.IsValid())
    {
        return TableStore::Open(pager, root, std::move(types), RowLayout(width));
    }
    MAPSQL_ASSIGN_OR_RETURN(
        std::unique_ptr<TableStore> store,
        TableStore::Create(pager, std::move(types), RowLayout(width), RecordVersion::kWide));
    pager.SetRoot(slot, store->Root());
    return store;
}

} // namespace

std::string_view PrivilegeName(Privilege privilege) noexcept
{
    switch (privilege)
    {
    case Privilege::kSelect:
        return "SELECT";
    case Privilege::kInsert:
        return "INSERT";
    case Privilege::kUpdate:
        return "UPDATE";
    case Privilege::kDelete:
        return "DELETE";
    case Privilege::kTruncate:
        return "TRUNCATE";
    case Privilege::kReferences:
        return "REFERENCES";
    case Privilege::kAlter:
        return "ALTER";
    case Privilege::kDrop:
        return "DROP";
    case Privilege::kCreate:
        return "CREATE";
    }
    return "SELECT";
}

bool HasColumns(Privilege privilege) noexcept
{
    switch (privilege)
    {
    case Privilege::kSelect:
    case Privilege::kInsert:
    case Privilege::kUpdate:
    case Privilege::kReferences:
        return true;
    default:
        return false;
    }
}

Status Database::LoadAccess()
{
    roles_by_name_.clear();
    memberships_.clear();
    grant_rows_.clear();
    owner_rows_.clear();
    MAPSQL_ASSIGN_OR_RETURN(roles_, OpenSystemTable(*pager_, kRolesSlot, TextTypes(1)));
    MAPSQL_RETURN_IF_ERROR(roles_->Scan(AllColumns(1),
                                        [&](RowId row, std::span<const Value> values) -> Status
                                        {
                                            if (values[0].IsNull())
                                            {
                                                return DamagedFile("the catalog has a role "
                                                                   "without a name");
                                            }
                                            roles_by_name_.emplace(values[0].GetBytes(), row);
                                            return Status::Ok();
                                        }));
    MAPSQL_ASSIGN_OR_RETURN(members_, OpenSystemTable(*pager_, kMembersSlot, TextTypes(2)));
    MAPSQL_RETURN_IF_ERROR(members_->Scan(
        AllColumns(2),
        [&](RowId row, std::span<const Value> values) -> Status
        {
            if (values[0].IsNull() || values[1].IsNull())
            {
                return DamagedFile("the catalog has a role membership it can't read");
            }
            memberships_.emplace(
                std::pair(std::string(values[0].GetBytes()), std::string(values[1].GetBytes())),
                row);
            return Status::Ok();
        }));
    MAPSQL_ASSIGN_OR_RETURN(grants_, OpenSystemTable(*pager_, kGrantsSlot, GrantTypes()));
    MAPSQL_RETURN_IF_ERROR(grants_->Scan(
        AllColumns(kGrantFields),
        [&](RowId row, std::span<const Value> values) -> Status
        {
            const std::optional<Privilege> privilege =
                values[2].IsNull() ? std::nullopt : PrivilegeFromName(values[2].GetBytes());
            if (values[0].IsNull() || values[1].IsNull() || !privilege || values[3].IsNull() ||
                values[4].IsNull())
            {
                return DamagedFile("the catalog has a grant it can't read");
            }
            grant_rows_.push_back(
                {GrantSchema{std::string(values[0].GetBytes()), std::string(values[1].GetBytes()),
                             *privilege, SplitNames(values[3].GetBytes()), values[4].GetBoolean()},
                 row});
            return Status::Ok();
        }));
    MAPSQL_ASSIGN_OR_RETURN(owners_, OpenSystemTable(*pager_, kOwnersSlot, TextTypes(3)));
    return owners_->Scan(
        AllColumns(3),
        [&](RowId row, std::span<const Value> values) -> Status
        {
            if (values[0].IsNull() || values[1].IsNull() || values[2].IsNull() ||
                (values[0].GetBytes() != "table" && values[0].GetBytes() != "routine"))
            {
                return DamagedFile("the catalog has an owner it can't read");
            }
            const OwnedKind kind =
                values[0].GetBytes() == "table" ? OwnedKind::kTable : OwnedKind::kRoutine;
            owner_rows_[{kind, std::string(values[1].GetBytes())}] = {
                std::string(values[2].GetBytes()), row};
            return Status::Ok();
        });
}

Status Database::CreateRole(std::string name)
{
    if (name.empty())
    {
        return Status(ErrorCode::kInvalidArgument, "a role needs a name");
    }
    if (FindUser(name) != nullptr)
    {
        return Status(ErrorCode::kAlreadyExists, "a user is called " + name);
    }
    if (IsRole(name))
    {
        return Status(ErrorCode::kAlreadyExists, "the role " + name + " already exists");
    }
    MAPSQL_ASSIGN_OR_RETURN(const RowId row, roles_->Append({{Value::Text(name)}}));
    roles_by_name_.emplace(std::move(name), row);
    return Status::Ok();
}

Status Database::DropRole(std::string_view name)
{
    const auto it = roles_by_name_.find(name);
    if (it == roles_by_name_.end())
    {
        return Status(ErrorCode::kNotFound, "there is no role " + std::string(name));
    }
    MAPSQL_RETURN_IF_ERROR(ForgetGrantee(name));
    MAPSQL_RETURN_IF_ERROR(roles_->Delete(it->second));
    roles_by_name_.erase(it);
    return Status::Ok();
}

bool Database::IsRole(std::string_view name) const
{
    return roles_by_name_.contains(name);
}

std::vector<std::string> Database::Roles() const
{
    std::vector<std::string> names;
    for (const auto &[name, row] : roles_by_name_)
    {
        names.push_back(name);
    }
    return names;
}

std::vector<std::string> Database::RolesOf(std::string_view name) const
{
    std::vector<std::string> found;
    std::vector<std::string> pending = {std::string(name)};
    while (!pending.empty())
    {
        const std::string member = std::move(pending.back());
        pending.pop_back();
        for (const auto &[pair, row] : memberships_)
        {
            if (pair.second == member &&
                std::find(found.begin(), found.end(), pair.first) == found.end())
            {
                found.push_back(pair.first);
                pending.push_back(pair.first);
            }
        }
    }
    std::sort(found.begin(), found.end());
    return found;
}

Status Database::GrantRole(const std::string &role, const std::string &member)
{
    if (!IsRole(role))
    {
        return Status(ErrorCode::kNotFound, "there is no role " + role);
    }
    if (!IsRole(member) && FindUser(member) == nullptr)
    {
        return Status(ErrorCode::kNotFound, "there is no user or role " + member);
    }
    const std::vector<std::string> above = RolesOf(role);
    if (role == member || std::find(above.begin(), above.end(), member) != above.end())
    {
        return Status(ErrorCode::kInvalidArgument,
                      "granting " + role + " to " + member + " would make a cycle of roles");
    }
    if (memberships_.contains({role, member}))
    {
        return Status::Ok();
    }
    MAPSQL_ASSIGN_OR_RETURN(const RowId row,
                            members_->Append({{Value::Text(role), Value::Text(member)}}));
    memberships_.emplace(std::pair(role, member), row);
    return Status::Ok();
}

Status Database::RevokeRole(std::string_view role, std::string_view member)
{
    const auto it = memberships_.find({std::string(role), std::string(member)});
    if (it == memberships_.end())
    {
        return Status(ErrorCode::kNotFound,
                      std::string(member) + " isn't a member of " + std::string(role));
    }
    MAPSQL_RETURN_IF_ERROR(members_->Delete(it->second));
    memberships_.erase(it);
    return Status::Ok();
}

Status Database::StoreGrant(GrantSchema grant)
{
    MAPSQL_ASSIGN_OR_RETURN(const RowId row, grants_->Append(GrantRow(grant)));
    grant_rows_.push_back({std::move(grant), row});
    return Status::Ok();
}

Status Database::Grant(GrantSchema grant)
{
    if (!IsRole(grant.grantee) && FindUser(grant.grantee) == nullptr)
    {
        return Status(ErrorCode::kNotFound, "there is no user or role " + grant.grantee);
    }
    for (std::size_t i = 0; i < grant_rows_.size(); ++i)
    {
        GrantSchema &existing = grant_rows_[i].first;
        if (existing.grantee != grant.grantee || existing.object != grant.object ||
            existing.privilege != grant.privilege)
        {
            continue;
        }
        GrantSchema merged = existing;
        merged.grantable = merged.grantable || grant.grantable;
        if (grant.columns.empty() || merged.columns.empty())
        {
            merged.columns.clear(); // the whole table
        }
        else
        {
            for (std::string &column : grant.columns)
            {
                if (std::find(merged.columns.begin(), merged.columns.end(), column) ==
                    merged.columns.end())
                {
                    merged.columns.push_back(std::move(column));
                }
            }
        }
        if (merged == existing)
        {
            return Status::Ok();
        }
        MAPSQL_RETURN_IF_ERROR(grants_->Delete(grant_rows_[i].second));
        grant_rows_.erase(grant_rows_.begin() + static_cast<std::ptrdiff_t>(i));
        return StoreGrant(std::move(merged));
    }
    return StoreGrant(std::move(grant));
}

Status Database::Revoke(const std::string &grantee, const std::string &object, Privilege privilege,
                        const std::vector<std::string> &columns)
{
    for (std::size_t i = 0; i < grant_rows_.size(); ++i)
    {
        const GrantSchema &existing = grant_rows_[i].first;
        if (existing.grantee != grantee || existing.object != object ||
            existing.privilege != privilege)
        {
            continue;
        }
        GrantSchema kept = existing;
        if (!columns.empty())
        {
            if (kept.columns.empty())
            {
                break; // the whole table was granted: columns can't be taken out of it
            }
            std::erase_if(
                kept.columns, [&](const std::string &column)
                { return std::find(columns.begin(), columns.end(), column) != columns.end(); });
            if (kept.columns == existing.columns)
            {
                break;
            }
        }
        MAPSQL_RETURN_IF_ERROR(grants_->Delete(grant_rows_[i].second));
        grant_rows_.erase(grant_rows_.begin() + static_cast<std::ptrdiff_t>(i));
        if (!columns.empty() && !kept.columns.empty())
        {
            return StoreGrant(std::move(kept));
        }
        return Status::Ok();
    }
    return Status(ErrorCode::kNotFound,
                  grantee + " has no " + std::string(PrivilegeName(privilege)) + " privilege " +
                      (object.empty() ? "on the database" : "on " + object) + " to revoke");
}

std::vector<const GrantSchema *> Database::Grants() const
{
    std::vector<const GrantSchema *> grants;
    for (const auto &[grant, row] : grant_rows_)
    {
        grants.push_back(&grant);
    }
    return grants;
}

Status Database::SetOwner(OwnedKind kind, const std::string &name, std::optional<std::string> owner)
{
    SchemaChanged();
    const auto key = std::pair(kind, name);
    if (const auto it = owner_rows_.find(key); it != owner_rows_.end())
    {
        MAPSQL_RETURN_IF_ERROR(owners_->Delete(it->second.second));
        owner_rows_.erase(it);
    }
    if (owner)
    {
        MAPSQL_ASSIGN_OR_RETURN(const RowId row,
                                owners_->Append({{Value::Text(std::string(OwnedKindName(kind))),
                                                  Value::Text(name), Value::Text(*owner)}}));
        owner_rows_[key] = {std::move(*owner), row};
    }
    return Status::Ok();
}

std::optional<std::string> Database::Owner(OwnedKind kind, std::string_view name) const
{
    const auto it = owner_rows_.find({kind, std::string(name)});
    if (it == owner_rows_.end())
    {
        return std::nullopt;
    }
    return it->second.first;
}

Status Database::ForgetObject(OwnedKind kind, std::string_view name)
{
    if (kind == OwnedKind::kTable)
    {
        for (std::size_t i = grant_rows_.size(); i-- > 0;)
        {
            if (grant_rows_[i].first.object == name)
            {
                MAPSQL_RETURN_IF_ERROR(grants_->Delete(grant_rows_[i].second));
                grant_rows_.erase(grant_rows_.begin() + static_cast<std::ptrdiff_t>(i));
            }
        }
    }
    return SetOwner(kind, std::string(name), std::nullopt);
}

Status Database::RenameObject(std::string_view name, const std::string &new_name)
{
    std::vector<GrantSchema> moved;
    for (std::size_t i = grant_rows_.size(); i-- > 0;)
    {
        if (grant_rows_[i].first.object == name)
        {
            MAPSQL_RETURN_IF_ERROR(grants_->Delete(grant_rows_[i].second));
            moved.push_back(std::move(grant_rows_[i].first));
            grant_rows_.erase(grant_rows_.begin() + static_cast<std::ptrdiff_t>(i));
        }
    }
    for (GrantSchema &grant : moved)
    {
        grant.object = new_name;
        MAPSQL_RETURN_IF_ERROR(StoreGrant(std::move(grant)));
    }
    const std::optional<std::string> owner = Owner(OwnedKind::kTable, name);
    MAPSQL_RETURN_IF_ERROR(SetOwner(OwnedKind::kTable, std::string(name), std::nullopt));
    return SetOwner(OwnedKind::kTable, new_name, owner);
}

Status Database::RenameGrantColumns(std::string_view table,
                                    const std::map<std::string, std::string, std::less<>> &renamed)
{
    for (std::size_t i = grant_rows_.size(); i-- > 0;)
    {
        const GrantSchema &grant = grant_rows_[i].first;
        if (grant.object != table || grant.columns.empty())
        {
            continue;
        }
        GrantSchema changed = grant;
        changed.columns.clear();
        for (const std::string &column : grant.columns)
        {
            if (const auto it = renamed.find(column); it != renamed.end())
            {
                changed.columns.push_back(it->second);
            }
        }
        if (changed == grant)
        {
            continue;
        }
        MAPSQL_RETURN_IF_ERROR(grants_->Delete(grant_rows_[i].second));
        grant_rows_.erase(grant_rows_.begin() + static_cast<std::ptrdiff_t>(i));
        if (!changed.columns.empty())
        {
            MAPSQL_RETURN_IF_ERROR(StoreGrant(std::move(changed)));
        }
    }
    return Status::Ok();
}

Status Database::ForgetGrantee(std::string_view name)
{
    for (std::size_t i = grant_rows_.size(); i-- > 0;)
    {
        if (grant_rows_[i].first.grantee == name)
        {
            MAPSQL_RETURN_IF_ERROR(grants_->Delete(grant_rows_[i].second));
            grant_rows_.erase(grant_rows_.begin() + static_cast<std::ptrdiff_t>(i));
        }
    }
    for (auto it = memberships_.begin(); it != memberships_.end();)
    {
        if (it->first.first == name || it->first.second == name)
        {
            MAPSQL_RETURN_IF_ERROR(members_->Delete(it->second));
            it = memberships_.erase(it);
        }
        else
        {
            ++it;
        }
    }
    for (auto it = owner_rows_.begin(); it != owner_rows_.end();)
    {
        if (it->second.first == name)
        {
            MAPSQL_RETURN_IF_ERROR(owners_->Delete(it->second.second));
            it = owner_rows_.erase(it);
        }
        else
        {
            ++it;
        }
    }
    return Status::Ok();
}

bool Database::IsSuperuser(const std::optional<std::string> &user) const
{
    if (!user)
    {
        return true;
    }
    const UserSchema *found = FindUser(*user);
    return found != nullptr && found->superuser;
}

bool Database::Allowed(const std::optional<std::string> &user, std::string_view object,
                       Privilege privilege, std::optional<std::string_view> column,
                       bool with_grant) const
{
    if (IsSuperuser(user))
    {
        return true;
    }
    if (!object.empty() && Owner(OwnedKind::kTable, object) == user)
    {
        return true;
    }
    std::vector<std::string> holders = RolesOf(*user);
    holders.push_back(*user);
    for (const auto &[grant, row] : grant_rows_)
    {
        if (grant.object != object || grant.privilege != privilege ||
            (with_grant && !grant.grantable) ||
            std::find(holders.begin(), holders.end(), grant.grantee) == holders.end())
        {
            continue;
        }
        if (grant.columns.empty() ||
            (column &&
             std::find(grant.columns.begin(), grant.columns.end(), *column) != grant.columns.end()))
        {
            return true;
        }
    }
    return false;
}

bool Database::AllowedSomewhere(const std::optional<std::string> &user, std::string_view object,
                                Privilege privilege) const
{
    if (Allowed(user, object, privilege))
    {
        return true;
    }
    std::vector<std::string> holders = RolesOf(*user);
    holders.push_back(*user);
    for (const auto &[grant, row] : grant_rows_)
    {
        if (grant.object == object && grant.privilege == privilege &&
            std::find(holders.begin(), holders.end(), grant.grantee) != holders.end())
        {
            return true;
        }
    }
    return false;
}

} // namespace mapsql
