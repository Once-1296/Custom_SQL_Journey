#include "catalog/database.h"

#include "common/utf8.h"
#include "storage/value_codec.h"

#include <cassert>
#include <set>
#include <utility>

namespace mapsql
{
namespace
{

constexpr std::size_t kTablesSlot = 0;
constexpr std::size_t kColumnsSlot = 1;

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

Status Damaged(const std::string &what)
{
    return Status(ErrorCode::kCorruption, "the database file is damaged: " + what);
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
    MAPSQL_RETURN_IF_ERROR(database->Bootstrap());
    return database;
}

Result<std::unique_ptr<Database>> Database::Open(std::unique_ptr<File> file,
                                                 const DatabaseOptions &options)
{
    std::unique_ptr<Database> database(new Database());
    MAPSQL_ASSIGN_OR_RETURN(database->pager_,
                            Pager::Open(std::move(file), {options.page_size, options.cache_pages}));
    MAPSQL_RETURN_IF_ERROR(database->Load());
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
    pager_->SetRoot(kTablesSlot, tables_->Root());
    pager_->SetRoot(kColumnsSlot, columns_->Root());
    return pager_->Flush();
}

Status Database::Load()
{
    const PageId tables_root = pager_->Root(kTablesSlot);
    const PageId columns_root = pager_->Root(kColumnsSlot);
    if (!tables_root.IsValid() || !columns_root.IsValid())
    {
        return Damaged("it has no catalog");
    }
    MAPSQL_ASSIGN_OR_RETURN(tables_,
                            TableStore::Open(*pager_, tables_root, TablesTypes(), RowLayout(4)));
    MAPSQL_ASSIGN_OR_RETURN(columns_,
                            TableStore::Open(*pager_, columns_root, ColumnsTypes(), RowLayout(6)));

    struct Columns
    {
        std::map<std::int64_t, std::pair<ColumnSchema, RowId>> by_position;
    };
    std::map<std::uint64_t, Columns> columns_of;
    MAPSQL_RETURN_IF_ERROR(columns_->Scan(
        AllColumns(6),
        [&](RowId row, std::span<const Value> values) -> Status
        {
            for (std::size_t i = 0; i < 5; ++i)
            {
                if (values[i].IsNull())
                {
                    return Damaged("the catalog has a column with missing fields");
                }
            }
            ColumnSchema column;
            column.name = std::string(values[2].GetBytes());
            Result<LogicalType> type = LogicalType::Parse(values[3].GetBytes());
            if (!type.IsOk())
            {
                return Damaged("the catalog has a column of an unknown type");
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
                return Damaged("the catalog has two columns in one position");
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
                    return Damaged("the catalog has a table with missing fields");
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
                    return Damaged("the catalog is missing a column of table " + name);
                }
                columns.push_back(entry.first);
                column_rows.push_back(entry.second);
            }
            if (columns.empty() || by_name_.contains(name))
            {
                return Damaged("the catalog's entry for table " + name + " is inconsistent");
            }
            MAPSQL_ASSIGN_OR_RETURN(
                std::unique_ptr<Table> table,
                LoadTable(id, name, PageId(static_cast<std::uint32_t>(values[2].GetInteger())),
                          std::string(values[3].GetBytes()), std::move(columns), row,
                          std::move(column_rows)));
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
        return Damaged("the catalog's layout for table " + table->name_ + " is invalid (" +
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
    return Status::Ok();
}

Status Database::RemoveFromCatalog(Table &table)
{
    MAPSQL_RETURN_IF_ERROR(tables_->Delete(table.catalog_row_));
    for (const RowId row : table.column_rows_)
    {
        MAPSQL_RETURN_IF_ERROR(columns_->Delete(row));
    }
    return Status::Ok();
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
    if (by_name_.contains(schema.name))
    {
        return Status(ErrorCode::kAlreadyExists, "the table " + schema.name + " already exists");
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
    std::unique_ptr<Table> table(new Table());
    table->id_ = next_id_;
    table->name_ = schema.name;
    table->columns_ = std::move(schema.columns);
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

Status Database::Flush()
{
    return pager_->Flush();
}

} // namespace mapsql
