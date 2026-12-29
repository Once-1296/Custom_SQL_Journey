/* mapsql.node: the native half of MapSQL's JavaScript binding, in plain Node-API (so Node, Bun
 * and Deno can load it). It wraps the C API (mapsql.h) in small functions; index.js builds the
 * JavaScript API on them.
 *
 * Values going in: null and undefined are NULL, booleans BOOLEAN, numbers BIGINT when they are
 * whole and safe (|n| <= 2^53 - 1) and DOUBLE otherwise, BigInts BIGINT, strings TEXT, and any
 * typed array, DataView or ArrayBuffer a BLOB. index.js turns Dates and typed values (decimals,
 * dates) into bindTyped calls.
 *
 * Values coming out: numbers for integers, which throw a RangeError beyond 2^53 - 1 unless the
 * statement wants BigInts; numbers for REAL and DOUBLE; exact text for DECIMAL, DATE, TIME and
 * TIMESTAMP; strings; Buffers for BLOBs (docs/reference/bindings.md). */
#define NAPI_VERSION 8
#include "mapsql.h"

#include <limits.h>
#include <math.h>
#include <node_api.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The error class index.js registers (MapsqlError); plain Error until then. */
static napi_ref error_class;

/* Leaves a JavaScript exception pending already: give up on this call. */
#define CHECK(call)                                                                                \
    do                                                                                             \
    {                                                                                              \
        if ((call) != napi_ok)                                                                     \
        {                                                                                          \
            return NULL;                                                                           \
        }                                                                                          \
    } while (0)

/* ----- Errors ------------------------------------------------------------------------------ */

/* Throws MapsqlError(message) with code (the code's name), errno (its number) and offset. */
static napi_value Throw(napi_env env, int code, const char *message, int offset)
{
    napi_value text, error, cls, name, number, where;
    if (napi_create_string_utf8(env, message, NAPI_AUTO_LENGTH, &text) != napi_ok)
    {
        return NULL;
    }
    if (error_class != NULL && napi_get_reference_value(env, error_class, &cls) == napi_ok &&
        cls != NULL)
    {
        CHECK(napi_new_instance(env, cls, 1, &text, &error));
    }
    else
    {
        CHECK(napi_create_error(env, NULL, text, &error));
    }
    CHECK(napi_create_string_utf8(env, mapsql_errstr(code), NAPI_AUTO_LENGTH, &name));
    CHECK(napi_create_int32(env, code, &number));
    CHECK(napi_create_int32(env, offset, &where));
    CHECK(napi_set_named_property(env, error, "code", name));
    CHECK(napi_set_named_property(env, error, "errno", number));
    CHECK(napi_set_named_property(env, error, "offset", where));
    napi_throw(env, error);
    return NULL;
}

/* The C API takes lengths as int: refuse a longer value rather than cut it. */
static napi_value TooLong(napi_env env)
{
    return Throw(env, MAPSQL_DATA_ERROR, "a value longer than 2147483647 bytes can't be bound", -1);
}

static napi_value ThrowFromDb(napi_env env, mapsql_db *db, int code)
{
    return Throw(env, code, mapsql_errmsg(db), mapsql_error_offset(db));
}

static napi_value Undefined(napi_env env)
{
    napi_value value;
    napi_get_undefined(env, &value);
    return value;
}

/* Reads `count` arguments into args (missing ones are undefined). */
static int Arguments(napi_env env, napi_callback_info info, size_t count, napi_value *args)
{
    size_t given = count;
    return napi_get_cb_info(env, info, &given, args, NULL, NULL) == napi_ok;
}

/* A string argument, malloc'ed; NULL with an exception pending if it isn't one. */
static char *StringArgument(napi_env env, napi_value value, size_t *length)
{
    size_t size;
    if (napi_get_value_string_utf8(env, value, NULL, 0, &size) != napi_ok)
    {
        napi_throw_type_error(env, NULL, "expected a string");
        return NULL;
    }
    char *text = malloc(size + 1);
    if (text == NULL)
    {
        napi_throw_error(env, NULL, "out of memory");
        return NULL;
    }
    napi_get_value_string_utf8(env, value, text, size + 1, &size);
    if (length != NULL)
    {
        *length = size;
    }
    return text;
}

/* ----- Handles ----------------------------------------------------------------------------- */

/* A connection: wrapped in a JavaScript object, closed when collected. */
typedef struct
{
    mapsql_db *db; /* NULL once closed */
} Db;

/* A statement: holds its connection's object, so the connection outlives it. */
typedef struct
{
    mapsql_stmt *stmt; /* NULL once finalized */
    Db *db;
    napi_ref owner;
    /* The array columns() last made, and its names and types (each ending in a NUL) as a key:
     * a statement run again usually has the same columns, so they aren't made again. */
    napi_ref columns;
    char *columns_key;
    size_t columns_key_size;
} Stmt;

static void FinalizeDb(napi_env env, void *data, void *hint)
{
    (void)env;
    (void)hint;
    Db *db = data;
    mapsql_close(db->db);
    free(db);
}

static void FinalizeStmt(napi_env env, void *data, void *hint)
{
    (void)hint;
    Stmt *stmt = data;
    mapsql_finalize(stmt->stmt); /* safe even after the connection closed */
    napi_delete_reference(env, stmt->owner);
    if (stmt->columns != NULL)
    {
        napi_delete_reference(env, stmt->columns);
    }
    free(stmt->columns_key);
    free(stmt);
}

static Db *GetDb(napi_env env, napi_value value)
{
    Db *db = NULL;
    if (napi_get_value_external(env, value, (void **)&db) != napi_ok || db == NULL)
    {
        napi_throw_type_error(env, NULL, "expected a connection");
        return NULL;
    }
    if (db->db == NULL)
    {
        Throw(env, MAPSQL_INVALID_ARGUMENT, "the database is closed", -1);
        return NULL;
    }
    return db;
}

static Stmt *GetStmt(napi_env env, napi_value value)
{
    Stmt *stmt = NULL;
    if (napi_get_value_external(env, value, (void **)&stmt) != napi_ok || stmt == NULL)
    {
        napi_throw_type_error(env, NULL, "expected a statement");
        return NULL;
    }
    if (stmt->stmt == NULL || stmt->db->db == NULL)
    {
        Throw(env, MAPSQL_INVALID_ARGUMENT,
              stmt->stmt == NULL ? "the statement is finalized" : "the database is closed", -1);
        return NULL;
    }
    return stmt;
}

/* ----- Connections ------------------------------------------------------------------------- */

/* open(uri, password?) -> connection */
static napi_value Open(napi_env env, napi_callback_info info)
{
    napi_value args[2], result;
    napi_valuetype password_type;
    char *password = NULL;
    mapsql_db *handle = NULL;
    CHECK(Arguments(env, info, 2, args) ? napi_ok : napi_generic_failure);
    char *uri = StringArgument(env, args[0], NULL);
    if (uri == NULL)
    {
        return NULL;
    }
    napi_typeof(env, args[1], &password_type);
    if (password_type == napi_string && (password = StringArgument(env, args[1], NULL)) == NULL)
    {
        free(uri);
        return NULL;
    }
    const int code = mapsql_open(uri, password, &handle);
    free(uri);
    free(password);
    if (code != MAPSQL_OK)
    {
        napi_value thrown =
            handle != NULL ? ThrowFromDb(env, handle, code) : Throw(env, code, "out of memory", -1);
        mapsql_close(handle);
        return thrown;
    }
    Db *db = malloc(sizeof(Db));
    if (db == NULL)
    {
        mapsql_close(handle);
        return Throw(env, MAPSQL_RESOURCE_EXHAUSTED, "out of memory", -1);
    }
    db->db = handle;
    if (napi_create_external(env, db, FinalizeDb, NULL, &result) != napi_ok)
    {
        FinalizeDb(env, db, NULL);
        return NULL;
    }
    return result;
}

/* close(connection) */
static napi_value Close(napi_env env, napi_callback_info info)
{
    napi_value args[1];
    Db *db = NULL;
    CHECK(Arguments(env, info, 1, args) ? napi_ok : napi_generic_failure);
    if (napi_get_value_external(env, args[0], (void **)&db) == napi_ok && db != NULL)
    {
        mapsql_close(db->db);
        db->db = NULL;
    }
    return Undefined(env);
}

/* exec(connection, sql) */
static napi_value Exec(napi_env env, napi_callback_info info)
{
    napi_value args[2];
    CHECK(Arguments(env, info, 2, args) ? napi_ok : napi_generic_failure);
    Db *db = GetDb(env, args[0]);
    char *sql = db != NULL ? StringArgument(env, args[1], NULL) : NULL;
    if (sql == NULL)
    {
        return NULL;
    }
    const int code = mapsql_exec(db->db, sql);
    free(sql);
    return code == MAPSQL_OK ? Undefined(env) : ThrowFromDb(env, db->db, code);
}

/* changes(connection) -> number */
static napi_value Changes(napi_env env, napi_callback_info info)
{
    napi_value args[1], result;
    CHECK(Arguments(env, info, 1, args) ? napi_ok : napi_generic_failure);
    Db *db = GetDb(env, args[0]);
    if (db == NULL)
    {
        return NULL;
    }
    CHECK(napi_create_int64(env, mapsql_changes(db->db), &result));
    return result;
}

/* inTransaction(connection) -> boolean */
static napi_value InTransaction(napi_env env, napi_callback_info info)
{
    napi_value args[1], result;
    CHECK(Arguments(env, info, 1, args) ? napi_ok : napi_generic_failure);
    Db *db = GetDb(env, args[0]);
    if (db == NULL)
    {
        return NULL;
    }
    CHECK(napi_get_boolean(env, mapsql_in_transaction(db->db) != 0, &result));
    return result;
}

/* ----- Statements -------------------------------------------------------------------------- */

/* prepare(connection, sql) -> statement */
static napi_value Prepare(napi_env env, napi_callback_info info)
{
    napi_value args[2], result;
    mapsql_stmt *handle = NULL;
    CHECK(Arguments(env, info, 2, args) ? napi_ok : napi_generic_failure);
    Db *db = GetDb(env, args[0]);
    char *sql = db != NULL ? StringArgument(env, args[1], NULL) : NULL;
    if (sql == NULL)
    {
        return NULL;
    }
    const int code = mapsql_prepare(db->db, sql, &handle);
    free(sql);
    if (code != MAPSQL_OK)
    {
        return ThrowFromDb(env, db->db, code);
    }
    Stmt *stmt = malloc(sizeof(Stmt));
    if (stmt == NULL)
    {
        mapsql_finalize(handle);
        return Throw(env, MAPSQL_RESOURCE_EXHAUSTED, "out of memory", -1);
    }
    stmt->stmt = handle;
    stmt->db = db;
    stmt->columns = NULL;
    stmt->columns_key = NULL;
    stmt->columns_key_size = 0;
    if (napi_create_reference(env, args[0], 1, &stmt->owner) != napi_ok)
    {
        mapsql_finalize(handle);
        free(stmt);
        return NULL;
    }
    if (napi_create_external(env, stmt, FinalizeStmt, NULL, &result) != napi_ok)
    {
        FinalizeStmt(env, stmt, NULL);
        return NULL;
    }
    return result;
}

/* finalize(statement) */
static napi_value Finalize(napi_env env, napi_callback_info info)
{
    napi_value args[1];
    Stmt *stmt = NULL;
    CHECK(Arguments(env, info, 1, args) ? napi_ok : napi_generic_failure);
    if (napi_get_value_external(env, args[0], (void **)&stmt) == napi_ok && stmt != NULL)
    {
        mapsql_finalize(stmt->stmt);
        stmt->stmt = NULL;
    }
    return Undefined(env);
}

/* parameterNames(statement) -> [":name" or null, ...] */
static napi_value ParameterNames(napi_env env, napi_callback_info info)
{
    napi_value args[1], result, item;
    CHECK(Arguments(env, info, 1, args) ? napi_ok : napi_generic_failure);
    Stmt *stmt = GetStmt(env, args[0]);
    if (stmt == NULL)
    {
        return NULL;
    }
    const int count = mapsql_bind_parameter_count(stmt->stmt);
    CHECK(napi_create_array_with_length(env, (size_t)count, &result));
    for (int i = 0; i < count; ++i)
    {
        const char *name = mapsql_bind_parameter_name(stmt->stmt, i + 1);
        if (name != NULL)
        {
            CHECK(napi_create_string_utf8(env, name, NAPI_AUTO_LENGTH, &item));
        }
        else
        {
            CHECK(napi_get_null(env, &item));
        }
        CHECK(napi_set_element(env, result, (uint32_t)i, item));
    }
    return result;
}

static napi_value Bound(napi_env env, Stmt *stmt, int code)
{
    return code == MAPSQL_OK ? Undefined(env) : ThrowFromDb(env, stmt->db->db, code);
}

/* The largest integer a double holds exactly, and so a JavaScript number. */
static const double kMaxSafe = 9007199254740991.0;

/* bind(statement, index, value) */
static napi_value Bind(napi_env env, napi_callback_info info)
{
    napi_value args[3];
    napi_valuetype type;
    int32_t index;
    CHECK(Arguments(env, info, 3, args) ? napi_ok : napi_generic_failure);
    Stmt *stmt = GetStmt(env, args[0]);
    if (stmt == NULL)
    {
        return NULL;
    }
    CHECK(napi_get_value_int32(env, args[1], &index));
    CHECK(napi_typeof(env, args[2], &type));
    switch (type)
    {
    case napi_undefined:
    case napi_null:
        return Bound(env, stmt, mapsql_bind_null(stmt->stmt, index));
    case napi_boolean:
    {
        bool value;
        CHECK(napi_get_value_bool(env, args[2], &value));
        return Bound(env, stmt, mapsql_bind_bool(stmt->stmt, index, value ? 1 : 0));
    }
    case napi_number:
    {
        double value;
        CHECK(napi_get_value_double(env, args[2], &value));
        if (value == trunc(value) && fabs(value) <= kMaxSafe)
        {
            return Bound(env, stmt, mapsql_bind_int64(stmt->stmt, index, (int64_t)value));
        }
        return Bound(env, stmt, mapsql_bind_double(stmt->stmt, index, value));
    }
    case napi_bigint:
    {
        int64_t value;
        bool lossless;
        CHECK(napi_get_value_bigint_int64(env, args[2], &value, &lossless));
        if (!lossless)
        {
            return Throw(env, MAPSQL_DATA_ERROR, "the BigInt doesn't fit a BIGINT", -1);
        }
        return Bound(env, stmt, mapsql_bind_int64(stmt->stmt, index, value));
    }
    case napi_string:
    {
        size_t length;
        char *text = StringArgument(env, args[2], &length);
        if (text == NULL)
        {
            return NULL;
        }
        if (length > INT_MAX)
        {
            free(text);
            return TooLong(env);
        }
        napi_value result =
            Bound(env, stmt, mapsql_bind_text(stmt->stmt, index, text, (int)length));
        free(text);
        return result;
    }
    case napi_object:
    {
        bool is_typed = false, is_view = false, is_buffer = false;
        void *data = NULL;
        size_t length = 0;
        napi_is_typedarray(env, args[2], &is_typed);
        napi_is_dataview(env, args[2], &is_view);
        napi_is_arraybuffer(env, args[2], &is_buffer);
        if (is_typed)
        {
            napi_typedarray_type kind;
            size_t elements, offset;
            napi_value buffer;
            CHECK(
                napi_get_typedarray_info(env, args[2], &kind, &elements, &data, &buffer, &offset));
            napi_value bytes_value;
            uint32_t bytes;
            CHECK(napi_get_named_property(env, args[2], "byteLength", &bytes_value));
            CHECK(napi_get_value_uint32(env, bytes_value, &bytes));
            length = bytes;
        }
        else if (is_view)
        {
            napi_value buffer;
            size_t offset;
            CHECK(napi_get_dataview_info(env, args[2], &length, &data, &buffer, &offset));
        }
        else if (is_buffer)
        {
            CHECK(napi_get_arraybuffer_info(env, args[2], &data, &length));
        }
        if (is_typed || is_view || is_buffer)
        {
            if (length > INT_MAX)
            {
                return TooLong(env);
            }
            return Bound(env, stmt, mapsql_bind_blob(stmt->stmt, index, data, (int)length));
        }
        break;
    }
    default:
        break;
    }
    char message[96];
    snprintf(message, sizeof(message), "can't bind this value to parameter %d", (int)index);
    return Throw(env, MAPSQL_INVALID_ARGUMENT, message, -1);
}

/* bindTyped(statement, index, type, text): mapsql_bind_typed */
static napi_value BindTyped(napi_env env, napi_callback_info info)
{
    napi_value args[4];
    int32_t index, type;
    size_t length;
    CHECK(Arguments(env, info, 4, args) ? napi_ok : napi_generic_failure);
    Stmt *stmt = GetStmt(env, args[0]);
    if (stmt == NULL)
    {
        return NULL;
    }
    CHECK(napi_get_value_int32(env, args[1], &index));
    CHECK(napi_get_value_int32(env, args[2], &type));
    char *text = StringArgument(env, args[3], &length);
    if (text == NULL)
    {
        return NULL;
    }
    if (length > INT_MAX)
    {
        free(text);
        return TooLong(env);
    }
    napi_value result =
        Bound(env, stmt, mapsql_bind_typed(stmt->stmt, index, type, text, (int)length));
    free(text);
    return result;
}

/* clearBindings(statement), reset(statement) */
static napi_value ClearBindings(napi_env env, napi_callback_info info)
{
    napi_value args[1];
    CHECK(Arguments(env, info, 1, args) ? napi_ok : napi_generic_failure);
    Stmt *stmt = GetStmt(env, args[0]);
    return stmt == NULL ? NULL : Bound(env, stmt, mapsql_clear_bindings(stmt->stmt));
}

static napi_value Reset(napi_env env, napi_callback_info info)
{
    napi_value args[1];
    CHECK(Arguments(env, info, 1, args) ? napi_ok : napi_generic_failure);
    Stmt *stmt = GetStmt(env, args[0]);
    return stmt == NULL ? NULL : Bound(env, stmt, mapsql_reset(stmt->stmt));
}

static napi_value ColumnValue(napi_env env, mapsql_stmt *stmt, int column, bool bigint)
{
    napi_value value;
    if (mapsql_column_is_null(stmt, column))
    {
        CHECK(napi_get_null(env, &value));
        return value;
    }
    switch (mapsql_column_type(stmt, column))
    {
    case MAPSQL_TYPE_BOOLEAN:
        CHECK(napi_get_boolean(env, mapsql_column_int64(stmt, column) != 0, &value));
        return value;
    case MAPSQL_TYPE_SMALLINT:
    case MAPSQL_TYPE_INTEGER:
    case MAPSQL_TYPE_BIGINT:
    {
        const int64_t number = mapsql_column_int64(stmt, column);
        if (bigint)
        {
            CHECK(napi_create_bigint_int64(env, number, &value));
            return value;
        }
        if ((double)number > kMaxSafe || (double)number < -kMaxSafe)
        {
            char message[240];
            snprintf(message, sizeof(message),
                     "the integer %lld in the column %s is beyond JavaScript's safe integers "
                     "(2^53 - 1); prepare the statement with { bigint: true } to read it",
                     (long long)number, mapsql_column_name(stmt, column));
            napi_throw_range_error(env, NULL, message);
            return NULL;
        }
        CHECK(napi_create_int64(env, number, &value));
        return value;
    }
    case MAPSQL_TYPE_REAL:
    case MAPSQL_TYPE_DOUBLE:
        CHECK(napi_create_double(env, mapsql_column_double(stmt, column), &value));
        return value;
    case MAPSQL_TYPE_TEXT:
    case MAPSQL_TYPE_VARCHAR:
        CHECK(napi_create_string_utf8(env, mapsql_column_blob(stmt, column),
                                      (size_t)mapsql_column_bytes(stmt, column), &value));
        return value;
    case MAPSQL_TYPE_BLOB:
        CHECK(napi_create_buffer_copy(env, (size_t)mapsql_column_bytes(stmt, column),
                                      mapsql_column_blob(stmt, column), NULL, &value));
        return value;
    default: /* DECIMAL, DATE, TIME, TIMESTAMP: their exact text */
        CHECK(napi_create_string_utf8(env, mapsql_column_text(stmt, column), NAPI_AUTO_LENGTH,
                                      &value));
        return value;
    }
}

/* step(statement, bigint) -> [values...] for the next row, or null when done */
static napi_value Step(napi_env env, napi_callback_info info)
{
    napi_value args[2], row;
    bool bigint = false;
    CHECK(Arguments(env, info, 2, args) ? napi_ok : napi_generic_failure);
    Stmt *stmt = GetStmt(env, args[0]);
    if (stmt == NULL)
    {
        return NULL;
    }
    napi_get_value_bool(env, args[1], &bigint);
    const int code = mapsql_step(stmt->stmt);
    if (code == MAPSQL_DONE)
    {
        CHECK(napi_get_null(env, &row));
        return row;
    }
    if (code != MAPSQL_ROW)
    {
        return ThrowFromDb(env, stmt->db->db, code);
    }
    const int count = mapsql_column_count(stmt->stmt);
    CHECK(napi_create_array_with_length(env, (size_t)count, &row));
    for (int i = 0; i < count; ++i)
    {
        napi_value value = ColumnValue(env, stmt->stmt, i, bigint);
        if (value == NULL)
        {
            return NULL;
        }
        CHECK(napi_set_element(env, row, (uint32_t)i, value));
    }
    return row;
}

/* columns(statement) -> [[name, type], ...] */
static napi_value Columns(napi_env env, napi_callback_info info)
{
    napi_value args[1], result, pair, name, type;
    CHECK(Arguments(env, info, 1, args) ? napi_ok : napi_generic_failure);
    Stmt *stmt = GetStmt(env, args[0]);
    if (stmt == NULL)
    {
        return NULL;
    }
    const int count = mapsql_column_count(stmt->stmt);
    size_t size = 0;
    for (int i = 0; i < count; ++i)
    {
        size += strlen(mapsql_column_name(stmt->stmt, i)) +
                strlen(mapsql_column_decltype(stmt->stmt, i)) + 2;
    }
    char *key = malloc(size + 1);
    if (key == NULL)
    {
        return Throw(env, MAPSQL_RESOURCE_EXHAUSTED, "out of memory", -1);
    }
    size_t at = 0;
    for (int i = 0; i < count; ++i)
    {
        const char *texts[2] = {mapsql_column_name(stmt->stmt, i),
                                mapsql_column_decltype(stmt->stmt, i)};
        for (int t = 0; t < 2; ++t)
        {
            const size_t length = strlen(texts[t]) + 1;
            memcpy(key + at, texts[t], length);
            at += length;
        }
    }
    if (stmt->columns != NULL && size == stmt->columns_key_size &&
        memcmp(key, stmt->columns_key, size) == 0)
    {
        free(key);
        CHECK(napi_get_reference_value(env, stmt->columns, &result));
        return result;
    }
    CHECK(napi_create_array_with_length(env, (size_t)count, &result));
    for (int i = 0; i < count; ++i)
    {
        CHECK(napi_create_string_utf8(env, mapsql_column_name(stmt->stmt, i), NAPI_AUTO_LENGTH,
                                      &name));
        CHECK(napi_create_string_utf8(env, mapsql_column_decltype(stmt->stmt, i), NAPI_AUTO_LENGTH,
                                      &type));
        CHECK(napi_create_array_with_length(env, 2, &pair));
        CHECK(napi_set_element(env, pair, 0, name));
        CHECK(napi_set_element(env, pair, 1, type));
        CHECK(napi_set_element(env, result, (uint32_t)i, pair));
    }
    if (stmt->columns != NULL)
    {
        napi_delete_reference(env, stmt->columns);
        stmt->columns = NULL;
    }
    free(stmt->columns_key);
    stmt->columns_key = key;
    stmt->columns_key_size = size;
    CHECK(napi_create_reference(env, result, 1, &stmt->columns));
    return result;
}

/* statementChanges(statement) -> number (-1 for a statement that changes no rows) */
static napi_value StatementChanges(napi_env env, napi_callback_info info)
{
    napi_value args[1], result;
    CHECK(Arguments(env, info, 1, args) ? napi_ok : napi_generic_failure);
    Stmt *stmt = GetStmt(env, args[0]);
    if (stmt == NULL)
    {
        return NULL;
    }
    CHECK(napi_create_int64(env, mapsql_stmt_changes(stmt->stmt), &result));
    return result;
}

/* addBatch(statement): the values bound now become one more row of the batch. */
static napi_value AddBatch(napi_env env, napi_callback_info info)
{
    napi_value args[1];
    CHECK(Arguments(env, info, 1, args) ? napi_ok : napi_generic_failure);
    Stmt *stmt = GetStmt(env, args[0]);
    return stmt == NULL ? NULL : Bound(env, stmt, mapsql_add_batch(stmt->stmt));
}

/* runBatch(statement): runs the batch as one statement; the rows changed in all. */
static napi_value RunBatch(napi_env env, napi_callback_info info)
{
    napi_value args[1], result;
    CHECK(Arguments(env, info, 1, args) ? napi_ok : napi_generic_failure);
    Stmt *stmt = GetStmt(env, args[0]);
    if (stmt == NULL)
    {
        return NULL;
    }
    const int code = mapsql_run_batch(stmt->stmt);
    if (code != MAPSQL_DONE)
    {
        return ThrowFromDb(env, stmt->db->db, code);
    }
    CHECK(napi_create_int64(env, mapsql_stmt_changes(stmt->stmt), &result));
    return result;
}

/* ----- The module -------------------------------------------------------------------------- */

/* setErrorClass(MapsqlError) */
static napi_value SetErrorClass(napi_env env, napi_callback_info info)
{
    napi_value args[1];
    CHECK(Arguments(env, info, 1, args) ? napi_ok : napi_generic_failure);
    if (error_class != NULL)
    {
        napi_delete_reference(env, error_class);
    }
    CHECK(napi_create_reference(env, args[0], 1, &error_class));
    return Undefined(env);
}

static napi_value Version(napi_env env, napi_callback_info info)
{
    (void)info;
    napi_value result;
    CHECK(napi_create_string_utf8(env, mapsql_version(), NAPI_AUTO_LENGTH, &result));
    return result;
}

static napi_value Init(napi_env env, napi_value exports)
{
    const napi_property_descriptor functions[] = {
        {"open", NULL, Open, NULL, NULL, NULL, napi_default, NULL},
        {"close", NULL, Close, NULL, NULL, NULL, napi_default, NULL},
        {"exec", NULL, Exec, NULL, NULL, NULL, napi_default, NULL},
        {"changes", NULL, Changes, NULL, NULL, NULL, napi_default, NULL},
        {"inTransaction", NULL, InTransaction, NULL, NULL, NULL, napi_default, NULL},
        {"prepare", NULL, Prepare, NULL, NULL, NULL, napi_default, NULL},
        {"finalize", NULL, Finalize, NULL, NULL, NULL, napi_default, NULL},
        {"parameterNames", NULL, ParameterNames, NULL, NULL, NULL, napi_default, NULL},
        {"bind", NULL, Bind, NULL, NULL, NULL, napi_default, NULL},
        {"bindTyped", NULL, BindTyped, NULL, NULL, NULL, napi_default, NULL},
        {"clearBindings", NULL, ClearBindings, NULL, NULL, NULL, napi_default, NULL},
        {"reset", NULL, Reset, NULL, NULL, NULL, napi_default, NULL},
        {"step", NULL, Step, NULL, NULL, NULL, napi_default, NULL},
        {"columns", NULL, Columns, NULL, NULL, NULL, napi_default, NULL},
        {"statementChanges", NULL, StatementChanges, NULL, NULL, NULL, napi_default, NULL},
        {"addBatch", NULL, AddBatch, NULL, NULL, NULL, napi_default, NULL},
        {"runBatch", NULL, RunBatch, NULL, NULL, NULL, napi_default, NULL},
        {"setErrorClass", NULL, SetErrorClass, NULL, NULL, NULL, napi_default, NULL},
        {"version", NULL, Version, NULL, NULL, NULL, napi_default, NULL},
    };
    if (napi_define_properties(env, exports, sizeof(functions) / sizeof(functions[0]), functions) !=
        napi_ok)
    {
        return NULL;
    }
    return exports;
}

NAPI_MODULE(NODE_GYP_MODULE_NAME, Init)
