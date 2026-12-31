#pragma once

#include "common/scram.h"
#include "common/status.h"
#include "index/table_index.h"
#include "layout/layout.h"
#include "storage/file.h"
#include "storage/pager.h"
#include "table/table_store.h"
#include "types/type.h"
#include "types/value.h"

#include <atomic>
#include <chrono>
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

enum class ConstraintKind : std::uint8_t
{
    kPrimaryKey,
    kUnique,
    kCheck,
    kForeignKey,
};

// What a foreign key does to the referencing rows when the row they refer to is deleted or its
// key changes. NO ACTION and RESTRICT both refuse the change (MapSQL has no deferred checks).
enum class ReferentialAction : std::uint8_t
{
    kNoAction,
    kRestrict,
    kCascade,
    kSetNull,
    kSetDefault,
};

std::string_view ConstraintKindName(ConstraintKind kind) noexcept; // "PRIMARY KEY", ...
std::string_view ActionName(ReferentialAction action) noexcept;    // "NO ACTION", ...

// A table constraint. Columns are positions in the table (and, for a foreign key, in the table
// it references).
struct ConstraintSchema
{
    ConstraintKind kind = ConstraintKind::kUnique;
    std::string name = {};
    std::vector<std::uint32_t> columns = {};
    std::string check_sql = {}; // CHECK: the condition as written
    // FOREIGN KEY: the referenced table and columns, and the actions.
    std::string references = {};
    std::vector<std::uint32_t> referenced_columns = {};
    ReferentialAction on_delete = ReferentialAction::kNoAction;
    ReferentialAction on_update = ReferentialAction::kNoAction;

    bool operator==(const ConstraintSchema &) const = default;
};

struct TableSchema
{
    std::string name;
    std::vector<ColumnSchema> columns;
    std::vector<ConstraintSchema> constraints = {};
};

// A view: a named query, stored as its SQL and bound whenever a query uses it.
struct ViewSchema
{
    std::string name;
    std::vector<std::string> columns; // the names the CREATE VIEW gave, or none
    std::string sql;                  // the query

    bool operator==(const ViewSchema &) const = default;
};

// A function or procedure written in SQL: its parameters, its result type (functions only) and
// its body, the statements between BEGIN and END as written.
struct RoutineParameter
{
    std::string name;
    LogicalType type;

    bool operator==(const RoutineParameter &) const = default;
};

struct RoutineSchema
{
    std::string name;
    bool is_function = true; // a procedure otherwise
    std::vector<RoutineParameter> parameters = {};
    LogicalType returns = {}; // functions only
    std::string body = {};

    bool operator==(const RoutineSchema &) const = default;
};

// A user the server lets in: their SCRAM credentials (none if they have no password, which
// means they can't log in), and whether they are a superuser, who may manage other users.
struct UserSchema
{
    std::string name;
    std::optional<ScramCredentials> credentials = {};
    bool superuser = false;

    bool operator==(const UserSchema &) const = default;
};

// What a grant allows (docs/reference/statements.md, "Users, roles and privileges").
enum class Privilege : std::uint8_t
{
    kSelect,
    kInsert,
    kUpdate,
    kDelete,
    kTruncate,
    kReferences,
    kAlter,
    kDrop,
    kCreate, // on the database: make tables, views, functions and procedures
};

std::string_view PrivilegeName(Privilege privilege) noexcept; // "SELECT", ...
// Whether the privilege may be limited to some columns.
bool HasColumns(Privilege privilege) noexcept;

// A privilege granted to a user or role on a table or view (`object`), or on the database
// (`object` empty), for some of its columns (`columns`, by name) or all of them (empty).
struct GrantSchema
{
    std::string grantee;
    std::string object;
    Privilege privilege = Privilege::kSelect;
    std::vector<std::string> columns = {};
    bool grantable = false; // WITH GRANT OPTION

    bool operator==(const GrantSchema &) const = default;
};

// What can be owned: tables and views (which share names), and functions and procedures.
enum class OwnedKind : std::uint8_t
{
    kTable,
    kRoutine,
};

// Where a column of a rewritten table (ALTER TABLE) gets its values: an old column (converted to
// the new type if it changed), or `fill` for every row.
struct ColumnSource
{
    std::optional<std::uint32_t> from;
    Value fill = {};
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
    const std::vector<ConstraintSchema> &Constraints() const noexcept { return constraints_; }
    const Layout &GetLayout() const noexcept { return store_->GetLayout(); }
    std::uint64_t RowCount() const noexcept { return store_->LiveRowCount(); }

    // Checks a row against the columns: the number of values, their types, NOT NULL, VARCHAR
    // lengths and DECIMAL precisions. Values are never converted: that is the binder's job.
    Status CheckRow(std::span<const Value> row) const;

    Result<RowId> Insert(std::span<const Value> row);
    // The same for a row CheckRow has passed (the statement's constraint checks did).
    Result<RowId> InsertChecked(std::span<const Value> row);
    Status Delete(RowId id);
    // Deletes these live rows, as Delete one by one would, reading their values only for the
    // indexes that need them (a zone map doesn't).
    Status DeleteMany(std::span<const RowId> ids);
    // Replaces a row, returning its ID afterwards: the same one when no column of a B+tree or hash
    // index changes and the new values fit where the old ones were, a new one otherwise.
    Result<RowId> Update(RowId id, std::span<const Value> row);
    // The same, when only the columns in `written` may differ from the stored row (an UPDATE's
    // SET columns): the stored row is read only if the row has to move.
    Result<RowId> Update(RowId id, std::span<const Value> row,
                         std::span<const std::uint32_t> written);
    Result<std::vector<Value>> Get(RowId id);
    // Calls `visit` for every live row, with all its columns, in ID order.
    Status Scan(const std::function<Status(RowId, std::span<const Value>)> &visit);
    Status Truncate();

    TableStore &Store() noexcept { return *store_; }

    // The table's indexes (index/table_index.h), which every change above keeps up to date: its
    // constraints' own first, then the others, by name.
    const std::vector<std::unique_ptr<TableIndex>> &Indexes() const noexcept { return indexes_; }
    TableIndex *FindIndex(std::string_view name) const;
    // The index that belongs to a constraint, or nullptr.
    TableIndex *ConstraintIndex(std::string_view constraint) const;

private:
    friend class Database;
    Table() = default;
    Status CheckKeys(std::span<const Value> row) const;
    // Update's work once the checks are done: `changed` are the columns that may differ, and
    // `stored` the stored row when it was read already.
    Result<RowId> UpdateColumns(RowId id, std::span<const Value> row,
                                std::span<const std::uint32_t> changed,
                                const std::vector<Value> *stored);

    std::uint64_t id_ = 0;
    std::string name_;
    std::vector<ColumnSchema> columns_;
    std::vector<ConstraintSchema> constraints_;
    std::unique_ptr<TableStore> store_;
    RowId catalog_row_;                  // its row in mapsql_tables
    std::vector<RowId> column_rows_;     // its rows in mapsql_columns
    std::vector<RowId> constraint_rows_; // its rows in mapsql_constraints
    std::vector<std::unique_ptr<TableIndex>> indexes_;
    std::vector<RowId> index_rows_; // their rows in mapsql_indexes
};

struct DatabaseOptions
{
    // The page size of a new database; an existing one keeps its own.
    std::uint32_t page_size = kDefaultPageSize;
    // Pages each connection keeps in memory (64 MiB of 4 KiB pages); a frame's memory is only
    // taken when a page first needs it, so a small database uses little.
    std::size_t cache_pages = 16384;
    // PBKDF2 rounds for passwords, for a new database (kDefaultPasswordIterations when unset):
    // more is slower to crack and slower to log in, and tests lower it. A database keeps its
    // count in the file; opening one with a different count is an error (SetPasswordIterations
    // changes it).
    std::optional<std::uint32_t> password_iterations = std::nullopt;
    // The write-ahead log's size, in frames, at which a commit copies it into the database file
    // (docs/internals/storage.md, "Checkpoints"). Tests lower it.
    std::uint64_t checkpoint_frames = PageStoreOptions{}.checkpoint_frames;
    // Threads a scan may use (executor.cpp, "Parallel scans"): 0 for one per core, 1 for none
    // besides the connection's own.
    std::size_t threads = 0;
    // The longest a statement may run, 0 for as long as it takes: one that runs longer stops
    // with kInterrupted (Database::CheckRunning). A server sets its own (ServerLimits).
    std::chrono::milliseconds statement_timeout{0};
};

// A database: one file holding a catalog of tables, each stored as its layout map says.
//
// The catalog is two system tables, stored like any other table with the row layout and found
// through the file header's root slots:
//   mapsql_tables  (id BIGINT, name TEXT, root BIGINT, layout TEXT)
//   mapsql_columns (table_id BIGINT, position INTEGER, name TEXT, type TEXT,
//                   not_null BOOLEAN, default_sql TEXT)
//   mapsql_constraints (table_id BIGINT, kind TEXT, name TEXT, columns TEXT, check_sql TEXT,
//                       references TEXT, referenced_columns TEXT, on_delete TEXT, on_update TEXT)
//   mapsql_views (name TEXT, columns TEXT, sql TEXT)
//   mapsql_routines (name TEXT, kind TEXT, parameters TEXT, returns TEXT, body TEXT)
//   mapsql_users (name TEXT, salt BLOB, iterations BIGINT, stored_key BLOB, server_key BLOB,
//                 superuser BOOLEAN)
//   mapsql_settings (name TEXT, value TEXT): password_iterations, catalog_version, and the
//                   server's secrets in hexadecimal (server_key, login_secret)
//   mapsql_indexes (name TEXT, table_id BIGINT, kind TEXT, unique BOOLEAN, columns TEXT,
//                   descending TEXT, constraint TEXT, root BIGINT)
// (column lists as positions: "0,2"; a view's column names separated by U+001F). A file from
// before constraints, views or routines gets those tables when it is opened. catalog_version
// counts changes to the system tables' columns: a file without it (version 1, Part 7 and
// before) has mapsql_users without superuser, and is brought up to date when it is opened. A
// routine's parameters are "name TYPE" pairs separated by U+001F. `layout` holds the normalized
// layout JSON, so the file describes itself completely.
//
// A Database object is one connection: it reads and changes the database in transactions
// (storage/pager.h), through a cache of its own, and keeps the catalog in memory. Connect() makes
// more connections to the same database, each with its own transactions; a transaction sees a
// snapshot, so another connection's commits appear when the next transaction begins (Begin()
// then loads the catalog again). Changes are atomic and durable at Commit(); a transaction starts
// by itself at the first access if Begin() didn't start one. Not thread-safe: one thread at a
// time per connection.
class Database
{
public:
    // A new database in `file`, which must be empty, with its write-ahead log in `wal` (without
    // one, in memory: what it holds is lost if the process stops before a checkpoint).
    static Result<std::unique_ptr<Database>> Create(std::unique_ptr<File> file,
                                                    const DatabaseOptions &options = {});
    static Result<std::unique_ptr<Database>> Create(std::unique_ptr<File> file,
                                                    std::unique_ptr<File> wal,
                                                    const DatabaseOptions &options = {});
    // Opens the database in `file`, recovering the committed transactions its log holds.
    static Result<std::unique_ptr<Database>> Open(std::unique_ptr<File> file,
                                                  const DatabaseOptions &options = {});
    static Result<std::unique_ptr<Database>> Open(std::unique_ptr<File> file,
                                                  std::unique_ptr<File> wal,
                                                  const DatabaseOptions &options = {});
    // Opens the database file at `path` with its log beside it (PATH-wal), creating the file if
    // it doesn't exist or is empty. kBusy if another process has it open; another open in this
    // process is another connection to the same database.
    static Result<std::unique_ptr<Database>> OpenPath(const std::string &path,
                                                      const DatabaseOptions &options = {});
    // A database that lives in memory and disappears with its last connection.
    static Result<std::unique_ptr<Database>> InMemory(const DatabaseOptions &options = {});
    // Another connection to this database (`options`' cache size applies; the rest are the
    // database's).
    Result<std::unique_ptr<Database>> Connect(const DatabaseOptions &options = {}) const;

    // The threads a scan may use, at least 1 (DatabaseOptions::threads).
    std::size_t ScanThreads() const noexcept;

    // Commits what this connection changed, as Flush() does, ignoring errors; call Flush()
    // first to see them. (A Session rolls back its own transaction before that.)
    ~Database();
    Database(const Database &) = delete;
    Database &operator=(const Database &) = delete;

    // kAlreadyExists if the name is taken; kInvalidArgument for a reserved name, too many or
    // repeated columns, a layout that doesn't fit the page size, or inconsistent constraints
    // (two primary keys, a foreign key to columns that aren't a key). A primary key's columns
    // become NOT NULL.
    Result<Table *> CreateTable(TableSchema schema, Layout layout);
    // kNotFound if there is no such table; kConstraintViolation if another table's foreign key
    // refers to it.
    Status DropTable(std::string_view name);
    // The tables with a foreign key that refers to `table` (which may include itself).
    std::vector<Table *> ReferencingTables(const Table &table) const;

    // ALTER TABLE: gives a table new columns and constraints, copying its rows as `sources`
    // says (one per new column), converting values whose column's type changed and checking
    // each row (NOT NULL, types). The layout keeps its kind; for a hybrid layout, new columns
    // get a group of their own. Other tables' foreign keys to the table follow its columns,
    // which must not include a dropped one. Constraints are not checked against the rows.
    // `convert` turns a value into a column's new type (the engine passes CAST).
    using Converter = std::function<Result<Value>(const Value &, const LogicalType &)>;
    Status RewriteTable(std::string_view name, std::vector<ColumnSchema> columns,
                        std::vector<ConstraintSchema> constraints,
                        std::vector<ColumnSource> sources, const Converter &convert);
    // ALTER TABLE ... RENAME TO; foreign keys that refer to the table follow it.
    Status RenameTable(std::string_view name, std::string new_name);

    // kAlreadyExists if a table or view has the name.
    Status CreateView(ViewSchema view);
    Status DropView(std::string_view name);
    const ViewSchema *FindView(std::string_view name) const;
    std::vector<const ViewSchema *> Views() const;

    // Functions and procedures share one namespace. kAlreadyExists if the name is taken.
    Status CreateRoutine(RoutineSchema routine);
    Status DropRoutine(std::string_view name);
    const RoutineSchema *FindRoutine(std::string_view name) const;
    std::vector<const RoutineSchema *> Routines() const;

    // Users (and in Part 10 their roles and privileges). Names are kept as written.
    Status CreateUser(UserSchema user);
    Status ReplaceUser(UserSchema user); // ALTER USER: same name, new credentials
    Status DropUser(std::string_view name);
    const UserSchema *FindUser(std::string_view name) const;
    std::vector<const UserSchema *> Users() const;
    // The PBKDF2 rounds every new password gets, the same for every user so that a server's
    // login challenges can't tell real users from unknown names (docs/reference/server.md).
    std::uint32_t PasswordIterations() const noexcept { return password_iterations_; }
    // Changes the rounds for passwords set from now on; users keep their old count until their
    // passwords change.
    Status SetPasswordIterations(std::uint32_t iterations);
    // A secret of `size` random bytes kept in the file under `name` (in mapsql_settings), made
    // the first time it is asked for: the server's long-term key and its login secret. Like the
    // users' keys, they are only as safe as the file (docs/reference/server.md).
    Result<std::string> Secret(std::string_view name, std::size_t size);
    // Roles: names to hang privileges on, which can't log in. Users and roles share one
    // namespace. Dropping a role drops its grants and memberships.
    Status CreateRole(std::string name);
    Status DropRole(std::string_view name);
    bool IsRole(std::string_view name) const;
    std::vector<std::string> Roles() const;
    // GRANT role TO member: kNotFound for an unknown role or member, kInvalidArgument when the
    // member is the role or already (perhaps through other roles) one of the role's own roles.
    Status GrantRole(const std::string &role, const std::string &member);
    // REVOKE role FROM member: kNotFound if the member doesn't belong to it directly.
    Status RevokeRole(std::string_view role, std::string_view member);
    // Every role `name` belongs to, directly or not.
    std::vector<std::string> RolesOf(std::string_view name) const;

    // GRANT: adds to what the grantee already had (columns, the grant option).
    Status Grant(GrantSchema grant);
    // REVOKE: takes the privilege away, or (with columns) those columns of a grant limited to
    // columns. kNotFound if there was nothing to take.
    Status Revoke(const std::string &grantee, const std::string &object, Privilege privilege,
                  const std::vector<std::string> &columns);
    std::vector<const GrantSchema *> Grants() const;
    // The owner of a table, view, function or procedure: who made it, or nobody (made by a
    // session without a user, or before Part 10), when only superusers may manage it.
    Status SetOwner(OwnedKind kind, const std::string &name, std::optional<std::string> owner);
    std::optional<std::string> Owner(OwnedKind kind, std::string_view name) const;

    // The user this connection acts as (the session's), or none for a session in this process,
    // which may do anything.
    void SetUser(std::optional<std::string> user) { user_ = std::move(user); }
    const std::optional<std::string> &User() const noexcept { return user_; }
    // Whether `user` (none: this process) is a superuser.
    bool IsSuperuser(const std::optional<std::string> &user) const;
    // Whether `user` may use `privilege` on `object` (empty: the database): as a superuser, its
    // owner, or through a grant to it or one of its roles. With `column`, a grant for that
    // column is enough; without, it must cover the whole table. `with_grant` asks for the right
    // to grant it too.
    bool Allowed(const std::optional<std::string> &user, std::string_view object,
                 Privilege privilege, std::optional<std::string_view> column = std::nullopt,
                 bool with_grant = false) const;
    // Whether `user` may use `privilege` on at least one column of `object`.
    bool AllowedSomewhere(const std::optional<std::string> &user, std::string_view object,
                          Privilege privilege) const;

    // CREATE INDEX: builds the index from the table's rows. kNotFound without the table;
    // kAlreadyExists if an index has the name; kInvalidArgument for a definition its kind can't
    // have; kConstraintViolation if a UNIQUE index meets two rows with one key; kDataError for a
    // row whose key is too long.
    Status CreateIndex(std::string_view table, IndexSchema index);
    // DROP INDEX: kNotFound; kConstraintViolation for an index that belongs to a constraint.
    Status DropIndex(std::string_view name);
    // The index of that name and its table, or {nullptr, nullptr}.
    std::pair<Table *, TableIndex *> FindIndex(std::string_view name) const;
    // A name no index has, from `base`: base, base1, base2, ...
    std::string FreeIndexName(const std::string &base) const;
    // The table's indexes as a layout map lists them (its constraints' left out).
    static std::vector<LayoutIndex> LayoutIndexes(const Table &table);

    // The table, or nullptr.
    Table *FindTable(std::string_view name) const;
    // Every user table, by name.
    std::vector<Table *> Tables() const;
    // Stores the table's rows in a new layout. Their row IDs change.
    Status ChangeLayout(std::string_view name, Layout layout);
    // The table's layout as JSON, every default spelled out.
    Result<std::string> LayoutJson(std::string_view name, bool pretty = true) const;

    // Transactions (see above). Begin starts one, if none is in progress, reading the latest
    // commit, and loads the catalog again when another connection changed the database.
    // Rollback forgets the transaction's changes (and loads the catalog again if there were
    // any). Savepoint returns a number for RollbackTo and Release, which keep the savepoint and
    // drop it with the later ones, respectively. RollbackTo and Rollback invalidate every Table
    // pointer when they undo anything, so nothing may be running a plan then.
    Status Begin();
    Status Commit();
    Status Rollback();
    Result<std::size_t> Savepoint();
    Status RollbackTo(std::size_t savepoint);
    void Release(std::size_t savepoint);
    bool InTransaction() const noexcept { return pager_->InTransaction(); }

    // Changes whenever tables, indexes, views, routines or owners may have changed, or the
    // catalog was read again (another connection's commit, a rollback): a plan made at one
    // version holds pointers that are only valid at that version.
    std::uint64_t SchemaVersion() const noexcept { return schema_version_; }
    // The same as Commit(), for code written before transactions.
    Status Flush() { return Commit(); }
    Pager &GetPager() noexcept { return *pager_; }
    // Group commit, for the server: this connection's commits wait for the store's SyncLog() to
    // reach the disk (Pager::SetDeferSyncs), which syncs once for every connection's.
    void SetGroupCommit(bool on) noexcept { pager_->SetDeferSyncs(on); }
    // Writes the catalog's own tables again and loads the catalog from them: while the pager is
    // compacting (VACUUM), that moves them to the front of the file.
    Status RewriteCatalog();
    // A setting in mapsql_settings (catalog_version, password_iterations), if it is there.
    std::optional<std::string> GetSetting(std::string_view name) const;

    // ----- Stopping a statement --------------------------------------------------------------
    // Each statement may run for at most `limit` (0: as long as it takes); one that runs longer
    // stops with kInterrupted at its next check (CheckRunning).
    void SetStatementTimeout(std::chrono::milliseconds limit) noexcept
    {
        options_.statement_timeout = limit;
    }
    std::chrono::milliseconds StatementTimeout() const noexcept
    {
        return options_.statement_timeout;
    }
    // Stops the statement running now, from any thread: it stops with kInterrupted at its next
    // check. Nothing happens when none runs (the next one starts afresh).
    void Interrupt() noexcept { interrupted_.store(true, std::memory_order_relaxed); }
    // kInterrupted when the statement running has been interrupted or has run past its time
    // limit. The executor asks at each batch of rows and row group, the interpreter at each step
    // of a script; from any thread a scan runs on.
    Status CheckRunning() const
    {
        if (!interrupted_.load(std::memory_order_relaxed) && !has_deadline_) [[likely]]
        {
            return Status::Ok();
        }
        return CheckRunningSlowly();
    }
    // While one lives, a statement runs (the session makes one for each it is given; those it
    // runs inside them don't count): its time limit starts, and an interrupt meant for an earlier
    // one is forgotten.
    class RunningStatement
    {
    public:
        explicit RunningStatement(Database &database) noexcept;
        ~RunningStatement();
        RunningStatement(const RunningStatement &) = delete;
        RunningStatement &operator=(const RunningStatement &) = delete;

    private:
        Database &database_;
    };

private:
    Database() = default;
    // Loads the catalog from the current transaction's pages, forgetting what was in memory.
    Status Reload();
    Status Bootstrap();
    // Writes a setting to mapsql_settings.
    Status SetSetting(const std::string &name, std::string value);
    // LoadCatalog, then marks the catalog's stores (TableStore::MarkCatalog) and notes the
    // schema counter the catalog in memory shows.
    Status Load();
    Status LoadCatalog();
    void MarkCatalogStores() noexcept;
    // Another connection committed changes to pages `changed` (sorted), none to the catalog: each
    // table and index reads again what it keeps of them, staying the same object (kept plans
    // point at them).
    Status RefreshTables(std::span<const PageId> changed);
    Status AddToCatalog(Table &table);
    Status RemoveFromCatalog(Table &table);
    Result<std::unique_ptr<Table>> LoadTable(std::uint64_t id, std::string name, PageId root,
                                             const std::string &layout,
                                             std::vector<ColumnSchema> columns, RowId catalog_row,
                                             std::vector<RowId> column_rows);
    Status CheckConstraints(const TableSchema &schema) const;
    Status LoadIndexes();
    // Makes an index over rows of `columns` and fills it from `store` (checking every key's
    // length, and with `check_unique` that a UNIQUE index's keys are). Nothing is left behind
    // on failure.
    Result<std::unique_ptr<TableIndex>> BuildIndex(const std::string &table,
                                                   const std::vector<ColumnSchema> &columns,
                                                   TableStore &store, IndexSchema schema,
                                                   bool check_unique);
    Status AddIndexToCatalog(Table &table, std::size_t index);
    // Indexes for the PRIMARY KEY and UNIQUE constraints that don't have one yet.
    Status IndexConstraints(Table &table);
    // The indexes `table` is to have once its rows are `store`'s, with `columns` and
    // `constraints`: its constraints' (keeping their names) and `secondary`, built without
    // touching the table, so a failure leaves it as it was. The session checks the constraints
    // themselves against the rows, so their indexes don't check uniqueness here.
    Result<std::vector<std::unique_ptr<TableIndex>>>
    PrepareIndexes(const Table &table, const std::vector<ColumnSchema> &columns,
                   const std::vector<ConstraintSchema> &constraints,
                   std::vector<IndexSchema> secondary, TableStore &store);
    // A layout map's indexes as index schemas for `table`, named (by default as
    // table_column_..._idx) so that no other table's index has the name.
    Result<std::vector<IndexSchema>> SchemasOf(const Table &table, const std::string &name,
                                               const std::vector<ColumnSchema> &columns,
                                               const std::vector<LayoutIndex> &indexes) const;
    // Replaces `table`'s indexes with prepared ones.
    Status InstallIndexes(Table &table, std::vector<std::unique_ptr<TableIndex>> indexes);
    // The indexes that don't belong to a constraint.
    static std::vector<IndexSchema> SecondaryIndexes(const Table &table);
    Status DropIndexes(Table &table);

    // The catalog in memory changed: kept plans are out of date, and the commit raises the
    // file's schema counter for other connections.
    void SchemaChanged() noexcept
    {
        ++schema_version_;
        pager_->NoteCatalogChange();
    }

    std::uint64_t schema_version_ = 0;
    std::uint64_t loaded_schema_counter_ = 0; // the file's schema counter the catalog shows
    std::unique_ptr<Pager> pager_;
    std::unique_ptr<TableStore> tables_;      // mapsql_tables
    std::unique_ptr<TableStore> columns_;     // mapsql_columns
    std::unique_ptr<TableStore> constraints_; // mapsql_constraints
    std::unique_ptr<TableStore> views_;       // mapsql_views
    struct StoredView
    {
        ViewSchema schema;
        RowId row;
    };
    std::map<std::string, StoredView, std::less<>> views_by_name_;
    std::unique_ptr<TableStore> routines_; // mapsql_routines
    struct StoredRoutine
    {
        RoutineSchema schema;
        RowId row;
    };
    std::map<std::string, StoredRoutine, std::less<>> routines_by_name_;
    std::unique_ptr<TableStore> users_; // mapsql_users
    struct StoredUser
    {
        UserSchema schema;
        RowId row;
    };
    std::map<std::string, StoredUser, std::less<>> users_by_name_;
    // Access control (Part 10): mapsql_roles, mapsql_role_members, mapsql_grants,
    // mapsql_owners.
    Status LoadAccess();
    Status ForgetGrantee(std::string_view name);
    // A dropped object's grants and owner go; a renamed one's follow it.
    Status ForgetObject(OwnedKind kind, std::string_view name);
    Status RenameObject(std::string_view name, const std::string &new_name);
    Status RenameGrantColumns(std::string_view table,
                              const std::map<std::string, std::string, std::less<>> &renamed);
    Status StoreGrant(GrantSchema grant);
    std::unique_ptr<TableStore> roles_;
    std::map<std::string, RowId, std::less<>> roles_by_name_;
    std::unique_ptr<TableStore> members_;
    std::map<std::pair<std::string, std::string>, RowId> memberships_; // (role, member)
    std::unique_ptr<TableStore> grants_;
    std::vector<std::pair<GrantSchema, RowId>> grant_rows_;
    std::unique_ptr<TableStore> owners_;
    std::map<std::pair<OwnedKind, std::string>, std::pair<std::string, RowId>> owner_rows_;
    std::optional<std::string> user_;
    std::unique_ptr<TableStore> index_store_; // mapsql_indexes
    std::unique_ptr<TableStore> settings_;    // mapsql_settings
    std::map<std::string, std::pair<std::string, RowId>, std::less<>> settings_by_name_;
    std::uint32_t password_iterations_ = kDefaultPasswordIterations;
    std::map<std::string, std::unique_ptr<Table>, std::less<>> by_name_;
    std::uint64_t next_id_ = 1;
    DatabaseOptions options_;
    // The statement running (RunningStatement): how deep, its deadline, and whether it has been
    // interrupted.
    Status CheckRunningSlowly() const;
    int running_depth_ = 0;
    bool has_deadline_ = false;
    std::chrono::steady_clock::time_point deadline_;
    std::atomic<bool> interrupted_{false};
};

} // namespace mapsql
