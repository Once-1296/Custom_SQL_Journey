// MapSQL's C++ API: RAII classes over the C API (mapsql.h), header-only. Errors are exceptions.
//
//     mapsql::cpp::Database db = mapsql::cpp::Database::Open("file:shop.db");
//     db.Exec("CREATE TABLE items (id BIGINT, name TEXT)");
//     mapsql::cpp::Statement insert = db.Prepare("INSERT INTO items VALUES (?, ?)");
//     insert.BindAll(1, "lamp");
//     insert.Run();
//     for (mapsql::cpp::Statement rows = db.Prepare("SELECT id, name FROM items"); rows.Step();)
//         std::cout << rows.Int64(0) << ' ' << rows.Text(0).value_or("NULL") << '\n';
//
// See docs/reference/bindings.md. The classes live in mapsql::cpp because the library's own C++
// classes use the namespace mapsql.

#pragma once

#include "mapsql.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace mapsql::cpp
{

// A failed call: the result code (MAPSQL_*), the message, and the byte offset in the statement
// the error is about (-1 for none).
class Error : public std::runtime_error
{
public:
    Error(int code, const std::string &message, int offset = -1)
        : std::runtime_error(message), code_(code), offset_(offset)
    {
    }

    int Code() const noexcept { return code_; }
    // "DataError", "SyntaxError", ...
    const char *CodeName() const noexcept { return mapsql_errstr(code_); }
    int Offset() const noexcept { return offset_; }

private:
    int code_;
    int offset_;
};

// A blob to bind, as opposed to text.
struct Blob
{
    std::span<const std::byte> bytes;
};

// A value of a type written as text, for mapsql_bind_typed: Typed{MAPSQL_TYPE_DECIMAL, "12.30"}.
struct Typed
{
    int type;
    std::string_view text;
};

class Statement;

class Database
{
public:
    // `uri` is file:PATH, PATH, :memory: or mapsql://USER@HOST[:PORT] (docs/reference/c-api.md).
    static Database Open(const std::string &uri, const std::string &password = {})
    {
        mapsql_db *db = nullptr;
        const int code = mapsql_open(uri.c_str(), password.c_str(), &db);
        if (code != MAPSQL_OK)
        {
            Error error(code, db != nullptr ? mapsql_errmsg(db) : "out of memory");
            mapsql_close(db);
            throw error;
        }
        return Database(db);
    }

    Database(Database &&other) noexcept : db_(std::exchange(other.db_, nullptr)) {}
    Database &operator=(Database &&other) noexcept
    {
        if (this != &other)
        {
            mapsql_close(db_);
            db_ = std::exchange(other.db_, nullptr);
        }
        return *this;
    }
    Database(const Database &) = delete;
    Database &operator=(const Database &) = delete;
    ~Database() { mapsql_close(db_); }

    // Runs every statement of a script.
    void Exec(const std::string &sql) { Check(mapsql_exec(db_, sql.c_str())); }
    // Prepares one statement; the Database must outlive it.
    Statement Prepare(const std::string &sql);
    // Rows changed by the last INSERT, UPDATE or DELETE.
    std::int64_t Changes() const noexcept { return mapsql_changes(db_); }
    // Whether a BEGIN waits for its COMMIT or ROLLBACK.
    bool InTransaction() const noexcept { return mapsql_in_transaction(db_) != 0; }
    // Runs `work` in a transaction: COMMIT when it returns, ROLLBACK (and rethrow) if it throws.
    template <typename Work>
    decltype(auto) Transaction(Work &&work);
    mapsql_db *Handle() const noexcept { return db_; }

    // Throws the connection's last error when `code` isn't MAPSQL_OK (or ROW or DONE).
    int Check(int code) const
    {
        if (code != MAPSQL_OK && code != MAPSQL_ROW && code != MAPSQL_DONE)
        {
            throw Error(code, mapsql_errmsg(db_), mapsql_error_offset(db_));
        }
        return code;
    }

private:
    explicit Database(mapsql_db *db) noexcept : db_(db) {}

    mapsql_db *db_;
};

class Statement
{
public:
    Statement(Statement &&other) noexcept
        : db_(other.db_), stmt_(std::exchange(other.stmt_, nullptr))
    {
    }
    Statement &operator=(Statement &&other) noexcept
    {
        if (this != &other)
        {
            mapsql_finalize(stmt_);
            db_ = other.db_;
            stmt_ = std::exchange(other.stmt_, nullptr);
        }
        return *this;
    }
    Statement(const Statement &) = delete;
    Statement &operator=(const Statement &) = delete;
    ~Statement() { mapsql_finalize(stmt_); }

    // ----- Parameters, numbered from 1 -----

    int ParameterCount() const noexcept { return mapsql_bind_parameter_count(stmt_); }
    // The number of ":name", throwing when the statement has no such parameter.
    int ParameterIndex(const std::string &name) const
    {
        const int index = mapsql_bind_parameter_index(stmt_, name.c_str());
        if (index == 0)
        {
            throw Error(MAPSQL_NOT_FOUND, "the statement has no parameter " + name);
        }
        return index;
    }

    Statement &Bind(int index, std::nullptr_t) { return Done(mapsql_bind_null(stmt_, index)); }
    Statement &Bind(int index, bool value)
    {
        return Done(mapsql_bind_bool(stmt_, index, value ? 1 : 0));
    }
    // Every integer type, as a BIGINT.
    template <typename Integer>
        requires(std::is_integral_v<Integer> && !std::is_same_v<Integer, bool>)
    Statement &Bind(int index, Integer value)
    {
        return Done(mapsql_bind_int64(stmt_, index, static_cast<std::int64_t>(value)));
    }
    Statement &Bind(int index, double value)
    {
        return Done(mapsql_bind_double(stmt_, index, value));
    }
    Statement &Bind(int index, std::string_view text)
    {
        return Done(mapsql_bind_text(stmt_, index, text.data(), static_cast<int>(text.size())));
    }
    Statement &Bind(int index, const char *text)
    {
        return text == nullptr ? Bind(index, nullptr) : Bind(index, std::string_view(text));
    }
    Statement &Bind(int index, const std::string &text)
    {
        return Bind(index, std::string_view(text));
    }
    Statement &Bind(int index, Blob blob)
    {
        return Done(
            mapsql_bind_blob(stmt_, index, blob.bytes.data(), static_cast<int>(blob.bytes.size())));
    }
    Statement &Bind(int index, Typed typed)
    {
        return Done(mapsql_bind_typed(stmt_, index, typed.type, typed.text.data(),
                                      static_cast<int>(typed.text.size())));
    }
    // An empty optional binds NULL.
    template <typename T>
    Statement &Bind(int index, const std::optional<T> &value)
    {
        return value ? Bind(index, *value) : Bind(index, nullptr);
    }
    template <typename T>
    Statement &Bind(const std::string &name, T &&value)
    {
        return Bind(ParameterIndex(name), std::forward<T>(value));
    }
    // Binds parameters 1, 2, ... in order.
    template <typename... T>
    Statement &BindAll(T &&...values)
    {
        int index = 0;
        (Bind(++index, std::forward<T>(values)), ...);
        return *this;
    }
    Statement &ClearBindings() { return Done(mapsql_clear_bindings(stmt_)); }

    // ----- Running -----

    // Moves to the next row: true while there is one. The first call runs the statement.
    bool Step() { return Check(mapsql_step(stmt_)) == MAPSQL_ROW; }
    // Runs a statement that returns no rows (or ignores them), then resets it for the next run.
    void Run()
    {
        while (Step())
        {
        }
        Reset();
    }
    Statement &Reset() { return Done(mapsql_reset(stmt_)); }

    // Batches (mapsql_add_batch): adds the values bound now as one more row.
    Statement &AddBatch() { return Done(mapsql_add_batch(stmt_)); }
    // Runs the statement for every row added, as one statement (all of them or none), and
    // returns the rows changed in all; Step then gives the rows the runs returned, if any.
    std::int64_t RunBatch()
    {
        Check(mapsql_run_batch(stmt_));
        return mapsql_stmt_changes(stmt_);
    }

    // ----- The current row's columns, counted from 0 -----

    int ColumnCount() const noexcept { return mapsql_column_count(stmt_); }
    std::string ColumnName(int column) const { return NonNull(mapsql_column_name(stmt_, column)); }
    // A MAPSQL_TYPE_* constant.
    int ColumnType(int column) const noexcept { return mapsql_column_type(stmt_, column); }
    // "DECIMAL(10, 2)".
    std::string ColumnDeclType(int column) const
    {
        return NonNull(mapsql_column_decltype(stmt_, column));
    }
    bool IsNull(int column) const noexcept { return mapsql_column_is_null(stmt_, column) != 0; }
    std::int64_t Int64(int column) const noexcept { return mapsql_column_int64(stmt_, column); }
    double Double(int column) const noexcept { return mapsql_column_double(stmt_, column); }
    // Any value as text ("12.30", "2026-12-24"); empty for NULL.
    std::optional<std::string> Text(int column) const
    {
        const char *text = mapsql_column_text(stmt_, column);
        if (text == nullptr)
        {
            return std::nullopt;
        }
        // Through the byte count, so text with zero bytes inside survives; the blob functions
        // read TEXT too.
        const int type = ColumnType(column);
        if (type == MAPSQL_TYPE_TEXT || type == MAPSQL_TYPE_VARCHAR)
        {
            return std::string(static_cast<const char *>(mapsql_column_blob(stmt_, column)),
                               static_cast<std::size_t>(mapsql_column_bytes(stmt_, column)));
        }
        return std::string(text);
    }
    // The bytes of a BLOB (or TEXT); valid until the next Step, Reset or Bind.
    std::span<const std::byte> Bytes(int column) const noexcept
    {
        const void *bytes = mapsql_column_blob(stmt_, column);
        return {static_cast<const std::byte *>(bytes),
                bytes == nullptr ? 0
                                 : static_cast<std::size_t>(mapsql_column_bytes(stmt_, column))};
    }

    mapsql_stmt *Handle() const noexcept { return stmt_; }

private:
    friend class Database;
    Statement(const Database &db, mapsql_stmt *stmt) noexcept : db_(&db), stmt_(stmt) {}

    int Check(int code) const { return db_->Check(code); }
    Statement &Done(int code)
    {
        Check(code);
        return *this;
    }
    static std::string NonNull(const char *text) { return text != nullptr ? text : ""; }

    const Database *db_;
    mapsql_stmt *stmt_;
};

inline Statement Database::Prepare(const std::string &sql)
{
    mapsql_stmt *stmt = nullptr;
    Check(mapsql_prepare(db_, sql.c_str(), &stmt));
    return Statement(*this, stmt);
}

// A transaction that rolls back unless committed: BEGIN when made, ROLLBACK when destroyed
// still open.
//
//     mapsql::cpp::Transaction tx(db);
//     db.Exec("UPDATE accounts SET balance = balance - 10 WHERE id = 1");
//     tx.Commit();
class Transaction
{
public:
    explicit Transaction(Database &db) : db_(&db) { db.Exec("BEGIN"); }
    Transaction(const Transaction &) = delete;
    Transaction &operator=(const Transaction &) = delete;
    ~Transaction()
    {
        if (db_ != nullptr && db_->InTransaction())
        {
            mapsql_exec(db_->Handle(), "ROLLBACK"); // a destructor can't throw
        }
    }

    void Commit()
    {
        Database *db = std::exchange(db_, nullptr);
        db->Exec("COMMIT");
    }
    void Rollback()
    {
        Database *db = std::exchange(db_, nullptr);
        db->Exec("ROLLBACK");
    }

private:
    Database *db_;
};

template <typename Work>
decltype(auto) Database::Transaction(Work &&work)
{
    cpp::Transaction transaction(*this);
    if constexpr (std::is_void_v<decltype(work())>)
    {
        work();
        transaction.Commit();
    }
    else
    {
        decltype(auto) result = work();
        transaction.Commit();
        return result;
    }
}

// A server inside this process (docs/reference/server.md), stopped when destroyed.
class Server
{
public:
    // `address` "0.0.0.0" serves every address, "127.0.0.1" this machine only; port 0 picks one.
    static Server Start(const std::string &uri, const std::string &address, int port)
    {
        mapsql_server *server = nullptr;
        const int code = mapsql_server_start(uri.c_str(), address.c_str(), port, &server);
        if (code != MAPSQL_OK)
        {
            Error error(code, mapsql_server_errmsg(server));
            mapsql_server_stop(server);
            throw error;
        }
        return Server(server);
    }

    Server(Server &&other) noexcept : server_(std::exchange(other.server_, nullptr)) {}
    Server &operator=(Server &&other) noexcept
    {
        if (this != &other)
        {
            mapsql_server_stop(server_);
            server_ = std::exchange(other.server_, nullptr);
        }
        return *this;
    }
    Server(const Server &) = delete;
    Server &operator=(const Server &) = delete;
    ~Server() { mapsql_server_stop(server_); }

    int Port() const noexcept { return mapsql_server_port(server_); }

private:
    explicit Server(mapsql_server *server) noexcept : server_(server) {}

    mapsql_server *server_;
};

} // namespace mapsql::cpp
