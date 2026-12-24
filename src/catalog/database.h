#pragma once

#include "common/status.h"
#include "layout/layout.h"
#include "storage/file.h"
#include "storage/pager.h"
#include "table/table_store.h"
#include "types/type.h"
#include "types/value.h"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mapsql
{

struct ColumnSchema
{
    std::string name;
    LogicalType type;
    bool not_null = false;
    // The DEFAULT expression as written in SQL; Part 4's executor evaluates it.
    std::optional<std::string> default_sql;

    bool operator==(const ColumnSchema &) const = default;
};

struct TableSchema
{
    std::string name;
    std::vector<ColumnSchema> columns;
};

inline constexpr std::size_t kMaxColumns = 1000;
// Table names starting with this are reserved for the catalog's own tables.
inline constexpr std::string_view kSystemPrefix = "mapsql_";

// A user table: its schema, layout and rows.
class Table
{
public:
    Table(const Table &) = delete;
    Table &operator=(const Table &) = delete;

    std::uint64_t Id() const noexcept { return id_; }
    const std::string &Name() const noexcept { return name_; }
    const std::vector<ColumnSchema> &Columns() const noexcept { return columns_; }
    std::vector<std::string> ColumnNames() const;
    std::vector<LogicalType> ColumnTypes() const;
    std::optional<std::uint32_t> FindColumn(std::string_view name) const;
    const Layout &GetLayout() const noexcept { return store_->GetLayout(); }
    std::uint64_t RowCount() const noexcept { return store_->LiveRowCount(); }

    // Checks a row against the columns: the number of values, their types, NOT NULL, VARCHAR
    // lengths and DECIMAL precisions. Values are never converted: that is the binder's job.
    Status CheckRow(std::span<const Value> row) const;

    Result<RowId> Insert(std::span<const Value> row);
    Status Delete(RowId id);
    // Replaces a row. The row gets a new ID, which is returned.
    Result<RowId> Update(RowId id, std::span<const Value> row);
    Result<std::vector<Value>> Get(RowId id);
    // Calls `visit` for every live row, with all its columns, in ID order.
    Status Scan(const std::function<Status(RowId, std::span<const Value>)> &visit);
    Status Truncate();

    TableStore &Store() noexcept { return *store_; }

private:
    friend class Database;
    Table() = default;

    std::uint64_t id_ = 0;
    std::string name_;
    std::vector<ColumnSchema> columns_;
    std::unique_ptr<TableStore> store_;
    RowId catalog_row_;              // its row in mapsql_tables
    std::vector<RowId> column_rows_; // its rows in mapsql_columns
};

struct DatabaseOptions
{
    // The page size of a new database; an existing one keeps its own.
    std::uint32_t page_size = kDefaultPageSize;
    std::size_t cache_pages = 2048;
};

// A database: one file holding a catalog of tables, each stored as its layout map says.
//
// The catalog is two system tables, stored like any other table with the row layout and found
// through the file header's root slots:
//   mapsql_tables  (id BIGINT, name TEXT, root BIGINT, layout TEXT)
//   mapsql_columns (table_id BIGINT, position INTEGER, name TEXT, type TEXT,
//                   not_null BOOLEAN, default_sql TEXT)
// `layout` holds the normalized layout JSON, so the file describes itself completely.
//
// Changes reach the file at Flush() (and when the buffer pool evicts pages). Without the
// write-ahead log (Part 9) nothing is atomic: a failure in the middle of a change can leave the
// database inconsistent. Not thread-safe.
class Database
{
public:
    static Result<std::unique_ptr<Database>> Create(std::unique_ptr<File> file,
                                                    const DatabaseOptions &options = {});
    static Result<std::unique_ptr<Database>> Open(std::unique_ptr<File> file,
                                                  const DatabaseOptions &options = {});
    // Opens the database file at `path`, creating it if it doesn't exist or is empty.
    static Result<std::unique_ptr<Database>> OpenPath(const std::string &path,
                                                      const DatabaseOptions &options = {});
    // A database that lives in memory and disappears with this object.
    static Result<std::unique_ptr<Database>> InMemory(const DatabaseOptions &options = {});

    // Flushes, ignoring errors; call Flush() first to see them.
    ~Database();
    Database(const Database &) = delete;
    Database &operator=(const Database &) = delete;

    // kAlreadyExists if the name is taken; kInvalidArgument for a reserved name, too many or
    // repeated columns, or a layout that doesn't fit the page size.
    Result<Table *> CreateTable(TableSchema schema, Layout layout);
    // kNotFound if there is no such table.
    Status DropTable(std::string_view name);
    // The table, or nullptr.
    Table *FindTable(std::string_view name) const;
    // Every user table, by name.
    std::vector<Table *> Tables() const;
    // Stores the table's rows in a new layout. Their row IDs change.
    Status ChangeLayout(std::string_view name, Layout layout);
    // The table's layout as JSON, every default spelled out.
    Result<std::string> LayoutJson(std::string_view name, bool pretty = true) const;

    Status Flush();
    Pager &GetPager() noexcept { return *pager_; }

private:
    Database() = default;
    Status Bootstrap();
    Status Load();
    Status AddToCatalog(Table &table);
    Status RemoveFromCatalog(Table &table);
    Result<std::unique_ptr<Table>> LoadTable(std::uint64_t id, std::string name, PageId root,
                                             const std::string &layout,
                                             std::vector<ColumnSchema> columns, RowId catalog_row,
                                             std::vector<RowId> column_rows);

    std::unique_ptr<Pager> pager_;
    std::unique_ptr<TableStore> tables_;  // mapsql_tables
    std::unique_ptr<TableStore> columns_; // mapsql_columns
    std::map<std::string, std::unique_ptr<Table>, std::less<>> by_name_;
    std::uint64_t next_id_ = 1;
};

} // namespace mapsql
