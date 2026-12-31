// The C API (include/mapsql.h), over client/connection.h. Every function catches exceptions (only
// std::bad_alloc can come out of the engine) so none crosses into C.

#include "mapsql.h"

#include "capi/uri.h"
#include "client/connection.h"
#include "common/sql_text.h"
#include "common/version.h"
#include "execution/cast.h"
#ifndef MAPSQL_OMIT_NETWORK
#include "server/server.h"
#endif
#include "types/number.h"

#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <vector>

struct mapsql_db
{
    std::unique_ptr<mapsql::Connection> connection;
    int code = MAPSQL_OK;
    std::string message;
    int offset = -1;
    std::int64_t changes = 0;
};

struct mapsql_stmt
{
    mapsql_db *db = nullptr;
    std::string sql;
    std::vector<std::string> names;    // of the parameters, by number
    std::vector<mapsql::Value> values; // of the parameters
    bool started = false;
    mapsql::StatementResult result;
    std::size_t next = 0;               // the row after the current one
    std::vector<std::string> decltypes; // the columns' types as SQL writes them
    std::vector<std::string> texts;     // mapsql_column_text's strings for the current row
    std::vector<bool> texts_made;
    std::int64_t changes = -1;                     // mapsql_stmt_changes
    std::vector<std::vector<mapsql::Value>> batch; // rows mapsql_add_batch added
};

namespace
{

using mapsql::ErrorCode;
using mapsql::Status;
using mapsql::Value;

int Succeed(mapsql_db *db)
{
    if (db != nullptr)
    {
        db->code = MAPSQL_OK;
        db->message.clear();
        db->offset = -1;
    }
    return MAPSQL_OK;
}

int Fail(mapsql_db *db, const Status &status)
{
    const int code = static_cast<int>(status.Code());
    if (db != nullptr)
    {
        db->code = code;
        db->message = status.Message();
        db->offset = status.Span() ? static_cast<int>(status.Span()->offset) : -1;
    }
    return code;
}

int Misuse(mapsql_db *db, std::string message)
{
    return Fail(db, Status(ErrorCode::kInvalidArgument, std::move(message)));
}

// Runs `body`, turning an exception into an error code.
template <typename Body>
int Guarded(mapsql_db *db, Body &&body)
{
    try
    {
        return body();
    }
    catch (const std::bad_alloc &)
    {
        return Fail(db, Status(ErrorCode::kResourceExhausted, "out of memory"));
    }
    catch (...)
    {
        return Fail(db, Status(ErrorCode::kInternal, "an unexpected exception"));
    }
}

// mapsql_bind_typed's value.
mapsql::Result<Value> ValueFromText(int type, std::string_view text)
{
    if (type == MAPSQL_TYPE_DECIMAL)
    {
        std::string_view digits = mapsql::TrimSpace(text);
        const bool negative = !digits.empty() && digits.front() == '-';
        if (!digits.empty() && (digits.front() == '-' || digits.front() == '+'))
        {
            digits.remove_prefix(1);
        }
        mapsql::Result<Value> number = mapsql::NumericLiteral(digits, negative);
        if (!number.IsOk() || number->Type().Id() == mapsql::TypeId::kDouble)
        {
            return Status(ErrorCode::kDataError,
                          "can't read " + mapsql::TextForMessage(text) +
                              " as a DECIMAL: it needs digits with an optional point, at most 18");
        }
        if (number->Type().Id() == mapsql::TypeId::kBigInt)
        {
            const std::int64_t value = number->GetInteger();
            MAPSQL_ASSIGN_OR_RETURN(
                const std::int64_t unscaled,
                mapsql::IntegerToDecimal(value, mapsql::LogicalType::Decimal(18, 0)));
            return Value::Decimal(unscaled, mapsql::LogicalType::Decimal(18, 0));
        }
        // DECIMAL(18, scale written), whatever its digits, as an integer is a BIGINT whatever
        // its size: rows of a batch then have one type, and run together on one plan.
        return Value::Decimal(number->GetInteger(),
                              mapsql::LogicalType::Decimal(18, number->Type().Scale()));
    }
    using mapsql::LogicalType;
    const auto cast = [&](LogicalType target)
    { return mapsql::CastValue(Value::Text(std::string(text)), target); };
    switch (type)
    {
    case MAPSQL_TYPE_BOOLEAN:
        return cast(LogicalType::Boolean());
    case MAPSQL_TYPE_SMALLINT:
        return cast(LogicalType::SmallInt());
    case MAPSQL_TYPE_INTEGER:
        return cast(LogicalType::Integer());
    case MAPSQL_TYPE_BIGINT:
        return cast(LogicalType::BigInt());
    case MAPSQL_TYPE_REAL:
        return cast(LogicalType::Real());
    case MAPSQL_TYPE_DOUBLE:
        return cast(LogicalType::Double());
    case MAPSQL_TYPE_DATE:
        return cast(LogicalType::Date());
    case MAPSQL_TYPE_TIME:
        return cast(LogicalType::Time());
    case MAPSQL_TYPE_TIMESTAMP:
        return cast(LogicalType::Timestamp());
    case MAPSQL_TYPE_TEXT:
        return Value::Text(std::string(text));
    case MAPSQL_TYPE_BLOB:
        return Value::Blob(std::string(text));
    default:
        return Status(ErrorCode::kInvalidArgument,
                      "mapsql_bind_typed needs a MAPSQL_TYPE_* constant other than "
                      "MAPSQL_TYPE_NULL and MAPSQL_TYPE_VARCHAR, not " +
                          std::to_string(type));
    }
}

int Bind(mapsql_stmt *stmt, int index, Value value)
{
    if (stmt == nullptr)
    {
        return MAPSQL_INVALID_ARGUMENT;
    }
    return Guarded(stmt->db,
                   [&]
                   {
                       if (index < 1 || static_cast<std::size_t>(index) > stmt->names.size())
                       {
                           return Misuse(stmt->db, "parameter " + std::to_string(index) +
                                                       " is out of range: the statement has " +
                                                       std::to_string(stmt->names.size()));
                       }
                       stmt->started = false; // binding resets a statement that has started
                       stmt->values[static_cast<std::size_t>(index) - 1] = std::move(value);
                       return Succeed(stmt->db);
                   });
}

// The current row's value in `column`, or nullptr when there is no such value.
const Value *Cell(mapsql_stmt *stmt, int column)
{
    if (stmt == nullptr || !stmt->started || stmt->next == 0 ||
        stmt->next > stmt->result.rows.size() || column < 0 ||
        static_cast<std::size_t>(column) >= stmt->result.columns.size())
    {
        return nullptr;
    }
    return &stmt->result.rows[stmt->next - 1][static_cast<std::size_t>(column)];
}

} // namespace

extern "C"
{

    const char *mapsql_version(void)
    {
        static const std::string version(mapsql::VersionString());
        return version.c_str();
    }

    const char *mapsql_errstr(int code)
    {
        switch (code)
        {
        case MAPSQL_ROW:
            return "Row";
        case MAPSQL_DONE:
            return "Done";
        default:
            return mapsql::ErrorCodeName(static_cast<ErrorCode>(code)).data();
        }
    }

    int mapsql_open(const char *uri, const char *password, mapsql_db **db)
    {
        if (db == nullptr)
        {
            return MAPSQL_INVALID_ARGUMENT;
        }
        *db = nullptr;
        try
        {
            *db = new mapsql_db();
        }
        catch (const std::bad_alloc &)
        {
            return MAPSQL_RESOURCE_EXHAUSTED;
        }
        return Guarded(*db,
                       [&]
                       {
                           if (uri == nullptr)
                           {
                               return Misuse(*db, "mapsql_open needs a URI");
                           }
                           mapsql::Result<std::unique_ptr<mapsql::Connection>> connection =
                               mapsql::OpenUri(uri, password != nullptr ? password : "");
                           if (!connection.IsOk())
                           {
                               return Fail(*db, connection.GetStatus());
                           }
                           (*db)->connection = std::move(*connection);
                           return Succeed(*db);
                       });
    }

    int mapsql_close(mapsql_db *db)
    {
        delete db;
        return MAPSQL_OK;
    }

    int mapsql_exec(mapsql_db *db, const char *sql)
    {
        if (db == nullptr || db->connection == nullptr)
        {
            return MAPSQL_INVALID_ARGUMENT;
        }
        return Guarded(db,
                       [&]
                       {
                           if (sql == nullptr)
                           {
                               return Misuse(db, "mapsql_exec needs SQL");
                           }
                           const mapsql::Result<std::optional<std::uint64_t>> changed =
                               db->connection->RunScript(sql);
                           if (!changed.IsOk())
                           {
                               return Fail(db, changed.GetStatus());
                           }
                           if (*changed)
                           {
                               db->changes = static_cast<std::int64_t>(**changed);
                           }
                           return Succeed(db);
                       });
    }

    int mapsql_prepare(mapsql_db *db, const char *sql, mapsql_stmt **stmt)
    {
        if (stmt == nullptr)
        {
            return MAPSQL_INVALID_ARGUMENT;
        }
        *stmt = nullptr;
        if (db == nullptr || db->connection == nullptr)
        {
            return MAPSQL_INVALID_ARGUMENT;
        }
        return Guarded(db,
                       [&]
                       {
                           if (sql == nullptr)
                           {
                               return Misuse(db, "mapsql_prepare needs SQL");
                           }
                           mapsql::Result<std::vector<std::string>> names =
                               db->connection->Prepare(sql);
                           if (!names.IsOk())
                           {
                               return Fail(db, names.GetStatus());
                           }
                           auto prepared = std::make_unique<mapsql_stmt>();
                           prepared->db = db;
                           prepared->sql = sql;
                           prepared->names = std::move(*names);
                           prepared->values.resize(prepared->names.size());
                           *stmt = prepared.release();
                           return Succeed(db);
                       });
    }

    int mapsql_finalize(mapsql_stmt *stmt)
    {
        delete stmt;
        return MAPSQL_OK;
    }

    int mapsql_bind_parameter_count(mapsql_stmt *stmt)
    {
        return stmt != nullptr ? static_cast<int>(stmt->names.size()) : 0;
    }

    int mapsql_bind_parameter_index(mapsql_stmt *stmt, const char *name)
    {
        if (stmt == nullptr || name == nullptr)
        {
            return 0;
        }
        for (std::size_t i = 0; i < stmt->names.size(); ++i)
        {
            if (stmt->names[i] == name)
            {
                return static_cast<int>(i + 1);
            }
        }
        return 0;
    }

    const char *mapsql_bind_parameter_name(mapsql_stmt *stmt, int index)
    {
        if (stmt == nullptr || index < 1 || static_cast<std::size_t>(index) > stmt->names.size() ||
            stmt->names[static_cast<std::size_t>(index) - 1].empty())
        {
            return nullptr;
        }
        return stmt->names[static_cast<std::size_t>(index) - 1].c_str();
    }

    int mapsql_bind_null(mapsql_stmt *stmt, int index)
    {
        return Bind(stmt, index, Value());
    }

    int mapsql_bind_bool(mapsql_stmt *stmt, int index, int value)
    {
        return Bind(stmt, index, Value::Boolean(value != 0));
    }

    int mapsql_bind_int64(mapsql_stmt *stmt, int index, int64_t value)
    {
        return Bind(stmt, index, Value::BigInt(value));
    }

    int mapsql_bind_double(mapsql_stmt *stmt, int index, double value)
    {
        return Bind(stmt, index, Value::Double(value == 0 ? 0.0 : value));
    }

    int mapsql_bind_text(mapsql_stmt *stmt, int index, const char *text, int length)
    {
        if (text == nullptr)
        {
            return Bind(stmt, index, Value());
        }
        const std::size_t size = length < 0 ? std::strlen(text) : static_cast<std::size_t>(length);
        return Bind(stmt, index, Value::Text(std::string(text, size)));
    }

    int mapsql_bind_blob(mapsql_stmt *stmt, int index, const void *bytes, int length)
    {
        if (bytes == nullptr && length > 0)
        {
            return Bind(stmt, index, Value());
        }
        return Bind(stmt, index,
                    Value::Blob(std::string(static_cast<const char *>(bytes),
                                            static_cast<std::size_t>(length < 0 ? 0 : length))));
    }

    int mapsql_bind_typed(mapsql_stmt *stmt, int index, int type, const char *text, int length)
    {
        if (stmt == nullptr)
        {
            return MAPSQL_INVALID_ARGUMENT;
        }
        if (text == nullptr)
        {
            return Bind(stmt, index, Value());
        }
        mapsql::Result<Value> value = Status(ErrorCode::kInternal, "");
        const int read = Guarded(
            stmt->db,
            [&]
            {
                value = ValueFromText(
                    type, std::string_view(text, length < 0 ? std::strlen(text)
                                                            : static_cast<std::size_t>(length)));
                return value.IsOk() ? MAPSQL_OK : Fail(stmt->db, value.GetStatus());
            });
        return read != MAPSQL_OK ? read : Bind(stmt, index, std::move(*value));
    }

    int mapsql_clear_bindings(mapsql_stmt *stmt)
    {
        if (stmt == nullptr)
        {
            return MAPSQL_INVALID_ARGUMENT;
        }
        for (Value &value : stmt->values)
        {
            value = Value();
        }
        stmt->started = false;
        return MAPSQL_OK;
    }

    int mapsql_step(mapsql_stmt *stmt)
    {
        if (stmt == nullptr)
        {
            return MAPSQL_INVALID_ARGUMENT;
        }
        return Guarded(stmt->db,
                       [&]
                       {
                           if (!stmt->started)
                           {
                               mapsql::Result<std::vector<mapsql::StatementResult>> results =
                                   stmt->db->connection->Execute(stmt->sql, stmt->values);
                               if (!results.IsOk())
                               {
                                   return Fail(stmt->db, results.GetStatus());
                               }
                               // The last result with columns, else the last one.
                               stmt->result = mapsql::StatementResult();
                               stmt->changes = -1;
                               for (mapsql::StatementResult &result : *results)
                               {
                                   if (result.changed)
                                   {
                                       stmt->db->changes =
                                           static_cast<std::int64_t>(*result.changed);
                                       stmt->changes = stmt->db->changes;
                                   }
                                   if (!result.columns.empty() || stmt->result.columns.empty())
                                   {
                                       stmt->result = std::move(result);
                                   }
                               }
                               stmt->decltypes.clear();
                               for (const mapsql::LogicalType &type : stmt->result.types)
                               {
                                   stmt->decltypes.push_back(type.ToString());
                               }
                               stmt->started = true;
                               stmt->next = 0;
                           }
                           Succeed(stmt->db);
                           if (stmt->next >= stmt->result.rows.size())
                           {
                               stmt->next = stmt->result.rows.size() + 1;
                               return MAPSQL_DONE;
                           }
                           ++stmt->next;
                           stmt->texts.assign(stmt->result.columns.size(), std::string());
                           stmt->texts_made.assign(stmt->result.columns.size(), false);
                           return MAPSQL_ROW;
                       });
    }

    int mapsql_add_batch(mapsql_stmt *stmt)
    {
        if (stmt == nullptr)
        {
            return MAPSQL_INVALID_ARGUMENT;
        }
        return Guarded(stmt->db,
                       [&]
                       {
                           stmt->batch.push_back(stmt->values);
                           Succeed(stmt->db);
                           return MAPSQL_OK;
                       });
    }

    int mapsql_run_batch(mapsql_stmt *stmt)
    {
        if (stmt == nullptr)
        {
            return MAPSQL_INVALID_ARGUMENT;
        }
        return Guarded(stmt->db,
                       [&]
                       {
                           std::vector<std::vector<Value>> rows = std::move(stmt->batch);
                           stmt->batch.clear();
                           // No rows: nothing runs, and nothing changes.
                           mapsql::StatementResult none;
                           none.changed = 0;
                           mapsql::Result<mapsql::StatementResult> total =
                               rows.empty() ? mapsql::Result<mapsql::StatementResult>(none)
                                            : stmt->db->connection->ExecuteBatch(stmt->sql, rows);
                           if (!total.IsOk())
                           {
                               return Fail(stmt->db, total.GetStatus());
                           }
                           stmt->result = std::move(total).Value();
                           stmt->changes = -1;
                           if (stmt->result.changed)
                           {
                               stmt->changes = static_cast<std::int64_t>(*stmt->result.changed);
                               stmt->db->changes = stmt->changes;
                           }
                           stmt->decltypes.clear();
                           for (const mapsql::LogicalType &type : stmt->result.types)
                           {
                               stmt->decltypes.push_back(type.ToString());
                           }
                           stmt->started = true;
                           stmt->next = 0;
                           Succeed(stmt->db);
                           return MAPSQL_DONE;
                       });
    }

    int64_t mapsql_stmt_changes(mapsql_stmt *stmt)
    {
        return stmt != nullptr && stmt->started ? stmt->changes : -1;
    }

    int mapsql_reset(mapsql_stmt *stmt)
    {
        if (stmt == nullptr)
        {
            return MAPSQL_INVALID_ARGUMENT;
        }
        stmt->started = false;
        stmt->next = 0;
        stmt->batch.clear(); // a batch not yet run, say one whose next row failed to bind
        return MAPSQL_OK;
    }

    int mapsql_column_count(mapsql_stmt *stmt)
    {
        return stmt != nullptr && stmt->started ? static_cast<int>(stmt->result.columns.size()) : 0;
    }

    const char *mapsql_column_name(mapsql_stmt *stmt, int column)
    {
        if (stmt == nullptr || !stmt->started || column < 0 ||
            static_cast<std::size_t>(column) >= stmt->result.columns.size())
        {
            return nullptr;
        }
        return stmt->result.columns[static_cast<std::size_t>(column)].c_str();
    }

    int mapsql_column_type(mapsql_stmt *stmt, int column)
    {
        if (stmt == nullptr || !stmt->started || column < 0 ||
            static_cast<std::size_t>(column) >= stmt->result.types.size())
        {
            return MAPSQL_TYPE_NULL;
        }
        return static_cast<int>(stmt->result.types[static_cast<std::size_t>(column)].Id());
    }

    const char *mapsql_column_decltype(mapsql_stmt *stmt, int column)
    {
        if (mapsql_column_name(stmt, column) == nullptr ||
            static_cast<std::size_t>(column) >= stmt->decltypes.size())
        {
            return nullptr;
        }
        return stmt->decltypes[static_cast<std::size_t>(column)].c_str();
    }

    int mapsql_column_is_null(mapsql_stmt *stmt, int column)
    {
        const Value *value = Cell(stmt, column);
        return value == nullptr || value->IsNull() ? 1 : 0;
    }

    int64_t mapsql_column_int64(mapsql_stmt *stmt, int column)
    {
        const Value *value = Cell(stmt, column);
        if (value == nullptr || value->IsNull())
        {
            return 0;
        }
        const mapsql::LogicalType &type = value->Type();
        switch (type.Id())
        {
        case mapsql::TypeId::kBoolean:
            return value->GetBoolean() ? 1 : 0;
        case mapsql::TypeId::kSmallInt:
        case mapsql::TypeId::kInteger:
        case mapsql::TypeId::kBigInt:
            return value->GetInteger();
        case mapsql::TypeId::kDecimal:
            return mapsql::WideDecimalToInteger(value->GetWideDecimal(), type.Scale(),
                                                mapsql::TypeId::kBigInt)
                .ValueOr(std::int64_t{0});
        case mapsql::TypeId::kReal:
        case mapsql::TypeId::kDouble:
            return mapsql::FloatToInteger(value->GetDouble(), mapsql::TypeId::kBigInt)
                .ValueOr(std::int64_t{0});
        default:
            return 0;
        }
    }

    double mapsql_column_double(mapsql_stmt *stmt, int column)
    {
        const Value *value = Cell(stmt, column);
        if (value == nullptr || value->IsNull())
        {
            return 0.0;
        }
        const mapsql::LogicalType &type = value->Type();
        switch (type.Id())
        {
        case mapsql::TypeId::kBoolean:
            return value->GetBoolean() ? 1.0 : 0.0;
        case mapsql::TypeId::kSmallInt:
        case mapsql::TypeId::kInteger:
        case mapsql::TypeId::kBigInt:
            return static_cast<double>(value->GetInteger());
        case mapsql::TypeId::kDecimal:
            return type.IsWideDecimal() ? value->GetWideDecimal().ToDouble(type.Scale())
                                        : mapsql::DecimalToFloat(value->GetInteger(), type.Scale());
        case mapsql::TypeId::kReal:
        case mapsql::TypeId::kDouble:
            return value->GetDouble();
        default:
            return 0.0;
        }
    }

    const char *mapsql_column_text(mapsql_stmt *stmt, int column)
    {
        const Value *value = Cell(stmt, column);
        if (value == nullptr || value->IsNull())
        {
            return nullptr;
        }
        try
        {
            const auto i = static_cast<std::size_t>(column);
            if (!stmt->texts_made[i])
            {
                stmt->texts[i] = value->ToString();
                stmt->texts_made[i] = true;
            }
            return stmt->texts[i].c_str();
        }
        catch (...)
        {
            return nullptr;
        }
    }

    const void *mapsql_column_blob(mapsql_stmt *stmt, int column)
    {
        const Value *value = Cell(stmt, column);
        if (value == nullptr || value->IsNull() ||
            (!value->Type().IsText() && value->Type().Id() != mapsql::TypeId::kBlob))
        {
            return nullptr;
        }
        return value->GetBytes().data();
    }

    int mapsql_column_bytes(mapsql_stmt *stmt, int column)
    {
        return mapsql_column_blob(stmt, column) != nullptr
                   ? static_cast<int>(Cell(stmt, column)->GetBytes().size())
                   : 0;
    }

    int64_t mapsql_changes(mapsql_db *db)
    {
        return db != nullptr ? db->changes : 0;
    }

    int mapsql_interrupt(mapsql_db *db)
    {
        // From any thread: only the result code, never the connection's error, which the thread
        // running the statement writes.
        if (db == nullptr || db->connection == nullptr)
        {
            return MAPSQL_INVALID_ARGUMENT;
        }
        return static_cast<int>(db->connection->Interrupt().Code());
    }

    int mapsql_statement_timeout(mapsql_db *db, int milliseconds)
    {
        if (db == nullptr || db->connection == nullptr)
        {
            return MAPSQL_INVALID_ARGUMENT;
        }
        if (milliseconds < 0)
        {
            return Misuse(db, "a statement's time limit is 0 (none) or more milliseconds, not " +
                                  std::to_string(milliseconds));
        }
        const Status set =
            db->connection->SetStatementTimeout(std::chrono::milliseconds(milliseconds));
        return set.IsOk() ? MAPSQL_OK : Fail(db, set);
    }

    int mapsql_in_transaction(mapsql_db *db)
    {
        return db != nullptr && db->connection != nullptr && db->connection->InTransaction() ? 1
                                                                                             : 0;
    }

    int mapsql_errcode(mapsql_db *db)
    {
        return db != nullptr ? db->code : MAPSQL_INVALID_ARGUMENT;
    }

    const char *mapsql_errmsg(mapsql_db *db)
    {
        return db != nullptr ? db->message.c_str() : "no connection";
    }

    int mapsql_error_offset(mapsql_db *db)
    {
        return db != nullptr ? db->offset : -1;
    }

} // extern "C"

// ----- The server -------------------------------------------------------------------------------

struct mapsql_server
{
#ifndef MAPSQL_OMIT_NETWORK
    std::unique_ptr<mapsql::Server> server;
#endif
    std::string message;
};

extern "C"
{

    int mapsql_server_start(const char *uri, const char *address, int port, mapsql_server **server)
    {
        if (server == nullptr)
        {
            return MAPSQL_INVALID_ARGUMENT;
        }
        *server = new (std::nothrow) mapsql_server();
        if (*server == nullptr)
        {
            return MAPSQL_RESOURCE_EXHAUSTED;
        }
        try
        {
            const auto fail = [&](const Status &status)
            {
                (*server)->message = status.Message();
                return static_cast<int>(status.Code());
            };
            if (uri == nullptr || address == nullptr || port < 0 || port > 65535)
            {
                return fail(Status(ErrorCode::kInvalidArgument,
                                   "mapsql_server_start needs a URI, an address and a port"));
            }
            const mapsql::Result<mapsql::Uri> parsed = mapsql::ParseUri(uri);
            if (!parsed.IsOk() || parsed->remote)
            {
                return fail(parsed.IsOk() ? Status(ErrorCode::kInvalidArgument,
                                                   "a server serves a file or :memory:, not " +
                                                       std::string(uri))
                                          : parsed.GetStatus());
            }
#ifdef MAPSQL_OMIT_NETWORK
            return fail(Status(ErrorCode::kNotSupported,
                               "this MapSQL was built without the network (MAPSQL_OMIT_NETWORK)"));
#else
            mapsql::Server::Options options;
            options.path = parsed->path;
            options.address = address;
            options.port = static_cast<std::uint16_t>(port);
            options.database = parsed->options;
            mapsql::Result<std::unique_ptr<mapsql::Server>> started =
                mapsql::Server::Start(options);
            if (!started.IsOk())
            {
                return fail(started.GetStatus());
            }
            (*server)->server = std::move(*started);
            return MAPSQL_OK;
#endif
        }
        catch (...)
        {
            (*server)->message = "out of memory";
            return MAPSQL_RESOURCE_EXHAUSTED;
        }
    }

    int mapsql_server_port(mapsql_server *server)
    {
#ifdef MAPSQL_OMIT_NETWORK
        static_cast<void>(server);
        return 0;
#else
        return server != nullptr && server->server != nullptr ? server->server->Port() : 0;
#endif
    }

    const char *mapsql_server_errmsg(mapsql_server *server)
    {
        return server != nullptr ? server->message.c_str() : "no server";
    }

    int mapsql_server_stop(mapsql_server *server)
    {
        delete server;
        return MAPSQL_OK;
    }

} // extern "C"
