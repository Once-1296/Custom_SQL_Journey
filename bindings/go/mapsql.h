/*
 * MapSQL's C API: one interface for an embedded database and for a server (mapsqld), modeled on
 * SQLite's. Every binding (C++, Python, JavaScript, Rust, Go) wraps it.
 *
 *     mapsql_db *db;
 *     if (mapsql_open("file:shop.db", NULL, &db) != MAPSQL_OK) { ... mapsql_errmsg(db) ... }
 *     mapsql_stmt *stmt;
 *     mapsql_prepare(db, "SELECT name FROM customers WHERE id = ?", &stmt);
 *     mapsql_bind_int64(stmt, 1, 42);
 *     while (mapsql_step(stmt) == MAPSQL_ROW)
 *         printf("%s\n", mapsql_column_text(stmt, 0));
 *     mapsql_finalize(stmt);
 *     mapsql_close(db);
 *
 * The URI picks the mode:
 *   file:PATH or a plain PATH   a database file, opened in this process (created if missing)
 *   :memory:                    a database in memory, gone when it is closed
 *   mapsql://USER@HOST[:PORT]   a mapsqld server (port 5480 by default), logging in as USER with
 *                               the password passed to mapsql_open, over an encrypted connection
 * A file URI may end with ?password_iterations=N, the PBKDF2 rounds for new passwords; a server
 * URI with ?server_key=KEY, the key the server must have (mapsqld prints it).
 *
 * Results: MAPSQL_OK (0), an error code (below), or MAPSQL_ROW / MAPSQL_DONE from mapsql_step.
 * After an error, mapsql_errcode, mapsql_errmsg and mapsql_error_offset describe it. A handle is
 * used by one thread at a time. Strings are UTF-8, and the pointers the API returns stay valid
 * until the next call on the same handle.
 */
#ifndef MAPSQL_H
#define MAPSQL_H

/* MAPSQL_API marks what the shared library exports. A program using MapSQL as a Windows DLL
 * defines MAPSQL_DLL (CMake's mapsql::shared does that); nothing else needs defining. */
#if defined(_WIN32)
#if defined(MAPSQL_BUILDING)
#define MAPSQL_API __declspec(dllexport)
#elif defined(MAPSQL_DLL)
#define MAPSQL_API __declspec(dllimport)
#else
#define MAPSQL_API
#endif
#elif defined(__GNUC__)
#define MAPSQL_API __attribute__((visibility("default")))
#else
#define MAPSQL_API
#endif

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

    typedef struct mapsql_db mapsql_db;     /* a connection */
    typedef struct mapsql_stmt mapsql_stmt; /* a prepared statement */

/* Result codes. The error codes are those of the engine, and stay as they are. */
#define MAPSQL_OK 0
#define MAPSQL_SYNTAX_ERROR 1         /* the text doesn't match the grammar */
#define MAPSQL_NOT_FOUND 2            /* no table, column, function, user... of that name */
#define MAPSQL_ALREADY_EXISTS 3       /* the name is taken */
#define MAPSQL_TYPE_ERROR 4           /* a value has the wrong type */
#define MAPSQL_DATA_ERROR 5           /* division by zero, overflow, a failed conversion */
#define MAPSQL_CONSTRAINT_VIOLATION 6 /* NOT NULL, UNIQUE, CHECK, FOREIGN KEY */
#define MAPSQL_IO_ERROR 7             /* a file or the network failed */
#define MAPSQL_CORRUPTION 8           /* the database file is damaged */
#define MAPSQL_BUSY 9                 /* another connection holds a lock */
#define MAPSQL_PERMISSION_DENIED 10   /* wrong password, or not allowed */
#define MAPSQL_INVALID_ARGUMENT 11    /* the API was called wrongly */
#define MAPSQL_NOT_SUPPORTED 12       /* valid, but not implemented */
#define MAPSQL_INTERNAL 13            /* a bug in MapSQL */
#define MAPSQL_RESOURCE_EXHAUSTED 14  /* out of memory, buffer frames, ... */
#define MAPSQL_RAISED 15              /* a script's RAISE */
#define MAPSQL_INTERRUPTED 16         /* mapsql_interrupt, or the statement's time limit */
#define MAPSQL_ROW 100                /* mapsql_step: a row is ready */
#define MAPSQL_DONE 101               /* mapsql_step: the statement has finished */

/* Column types (the engine's type numbers, which are also stored in database files). */
#define MAPSQL_TYPE_NULL 0 /* an untyped NULL, such as SELECT NULL */
#define MAPSQL_TYPE_BOOLEAN 1
#define MAPSQL_TYPE_SMALLINT 2
#define MAPSQL_TYPE_INTEGER 3
#define MAPSQL_TYPE_BIGINT 4
#define MAPSQL_TYPE_REAL 5
#define MAPSQL_TYPE_DOUBLE 6
#define MAPSQL_TYPE_DECIMAL 7
#define MAPSQL_TYPE_TEXT 8
#define MAPSQL_TYPE_VARCHAR 9
#define MAPSQL_TYPE_BLOB 10
#define MAPSQL_TYPE_DATE 11
#define MAPSQL_TYPE_TIME 12
#define MAPSQL_TYPE_TIMESTAMP 13

    /* The version, "2.0.0" (with "-SUFFIX" for pre-releases: "2.1.0-dev") */
    MAPSQL_API const char *mapsql_version(void);
    /* The name of a result code: "DataError", "Row", "Done". */
    MAPSQL_API const char *mapsql_errstr(int code);

    /* Opens a connection. *db is set even when opening fails, so the error can be read; close it
     * either way. `password` is for mapsql:// URIs and ignored otherwise (may be NULL). */
    MAPSQL_API int mapsql_open(const char *uri, const char *password, mapsql_db **db);
    /* Closes the connection and frees it (NULL is fine). Afterwards its statements may only be
     * finalized. */
    MAPSQL_API int mapsql_close(mapsql_db *db);

    /* Runs a script: every statement in `sql`, in order, stopping at the first error. Rows are
     * discarded. */
    MAPSQL_API int mapsql_exec(mapsql_db *db, const char *sql);

    /* Prepares one statement (a trailing ';' is fine). */
    MAPSQL_API int mapsql_prepare(mapsql_db *db, const char *sql, mapsql_stmt **stmt);
    /* Frees a statement (NULL is fine), even after its connection has closed. */
    MAPSQL_API int mapsql_finalize(mapsql_stmt *stmt);

    /* Parameters are numbered from 1 (see docs/reference/c-api.md); ones not bound are NULL.
     * Binding resets a statement that has started. */
    MAPSQL_API int mapsql_bind_parameter_count(mapsql_stmt *stmt);
    /* The number of the parameter named ":name" (with the colon), or 0. */
    MAPSQL_API int mapsql_bind_parameter_index(mapsql_stmt *stmt, const char *name);
    /* The name of parameter `index` (":name"), or NULL for a positional one or a number out of
     * range. */
    MAPSQL_API const char *mapsql_bind_parameter_name(mapsql_stmt *stmt, int index);
    MAPSQL_API int mapsql_bind_null(mapsql_stmt *stmt, int index);
    MAPSQL_API int mapsql_bind_bool(mapsql_stmt *stmt, int index, int value);
    MAPSQL_API int mapsql_bind_int64(mapsql_stmt *stmt, int index, int64_t value);
    MAPSQL_API int mapsql_bind_double(mapsql_stmt *stmt, int index, double value);
    /* `length` in bytes, or -1 for a NUL-terminated string. The text is copied. */
    MAPSQL_API int mapsql_bind_text(mapsql_stmt *stmt, int index, const char *text, int length);
    MAPSQL_API int mapsql_bind_blob(mapsql_stmt *stmt, int index, const void *bytes, int length);
    /* A value of `type` (a MAPSQL_TYPE_* constant) written as text, read as CAST(text AS type)
     * reads it: "2026-12-24" as a DATE, "12:30:00" as a TIME. A DECIMAL keeps the scale written:
     * "12.30" is DECIMAL(4, 2). This is how bindings pass exact decimals and dates. */
    MAPSQL_API int mapsql_bind_typed(mapsql_stmt *stmt, int index, int type, const char *text,
                                     int length);
    MAPSQL_API int mapsql_clear_bindings(mapsql_stmt *stmt);

    /* Runs the statement (on the first call) and moves to its next row: MAPSQL_ROW while there is
     * one, then MAPSQL_DONE. A script statement that produces several results gives the rows of the
     * last one that has columns. */
    MAPSQL_API int mapsql_step(mapsql_stmt *stmt);
    /* The rows this statement changed when it ran (the last change, for one that runs several),
     * or -1 when it changed none because it isn't an INSERT, UPDATE or DELETE, or hasn't run. */
    MAPSQL_API int64_t mapsql_stmt_changes(mapsql_stmt *stmt);
    /* Batches, for loading many rows: mapsql_add_batch adds the values bound now as one more
     * row (bind the next row's over them); mapsql_run_batch runs the statement once for each row
     * added, in order, as one statement: every row, or if one fails none of them (the error,
     * with the batch emptied either way). Then mapsql_stmt_changes gives the rows changed in all,
     * and mapsql_step the rows the runs returned, if any. An INSERT ... VALUES (?, ...) takes the
     * whole batch in one run, much faster than a step per row. */
    MAPSQL_API int mapsql_add_batch(mapsql_stmt *stmt);
    MAPSQL_API int mapsql_run_batch(mapsql_stmt *stmt);
    /* Makes the statement ready to run again, keeping its bindings; drops a batch not yet run. */
    MAPSQL_API int mapsql_reset(mapsql_stmt *stmt);

    /* The current row's columns, counted from 0. */
    MAPSQL_API int mapsql_column_count(mapsql_stmt *stmt);
    MAPSQL_API const char *mapsql_column_name(mapsql_stmt *stmt, int column);
    MAPSQL_API int mapsql_column_type(mapsql_stmt *stmt, int column);
    /* The column's type as SQL writes it: "DECIMAL(10, 2)". */
    MAPSQL_API const char *mapsql_column_decltype(mapsql_stmt *stmt, int column);
    MAPSQL_API int mapsql_column_is_null(mapsql_stmt *stmt, int column);
    /* Integers and booleans as they are; DECIMAL, REAL and DOUBLE rounded half away from zero;
     * other types and NULL give 0. */
    MAPSQL_API int64_t mapsql_column_int64(mapsql_stmt *stmt, int column);
    /* Numbers converted; other types and NULL give 0.0. */
    MAPSQL_API double mapsql_column_double(mapsql_stmt *stmt, int column);
    /* Any value as the shell shows it ("12.30", "2026-12-24", "TRUE"); NULL for NULL. */
    MAPSQL_API const char *mapsql_column_text(mapsql_stmt *stmt, int column);
    /* The bytes of a BLOB, TEXT or VARCHAR (NULL for other types and NULL), and their count. */
    MAPSQL_API const void *mapsql_column_blob(mapsql_stmt *stmt, int column);
    MAPSQL_API int mapsql_column_bytes(mapsql_stmt *stmt, int column);

    /* Rows changed by the last INSERT, UPDATE or DELETE that finished on this connection. */
    MAPSQL_API int64_t mapsql_changes(mapsql_db *db);

    /* Stops the statement running on `db`, from any thread: it fails with MAPSQL_INTERRUPTED
     * within a batch of rows or a step of a script. Nothing happens when none runs. Sets no error
     * message (the thread running the statement owns them). MAPSQL_NOT_SUPPORTED for a server's
     * connection: a server stops statements that run past its own limit instead. */
    MAPSQL_API int mapsql_interrupt(mapsql_db *db);
    /* Each statement on `db` may run for at most `milliseconds` from now on (0, the default: no
     * limit); one that runs longer fails with MAPSQL_INTERRUPTED. Also ?statement_timeout=MS in
     * a file URI. MAPSQL_NOT_SUPPORTED for a server's connection (mapsqld --statement-timeout). */
    MAPSQL_API int mapsql_statement_timeout(mapsql_db *db, int milliseconds);

    /* 1 while a BEGIN on this connection waits for its COMMIT or ROLLBACK, else 0 (as of the
       last statement that finished; over the network, as the server's last reply said). */
    MAPSQL_API int mapsql_in_transaction(mapsql_db *db);

    /* The last error on the connection (or on one of its statements). */
    MAPSQL_API int mapsql_errcode(mapsql_db *db);
    MAPSQL_API const char *mapsql_errmsg(mapsql_db *db);
    /* The byte offset in the statement's text that the error is about, or -1. */
    MAPSQL_API int mapsql_error_offset(mapsql_db *db);

    /* A server, inside this process (as mapsqld runs one): serves the database at `uri` (a file or
     * :memory:) on `address` ("0.0.0.0" for every address, "127.0.0.1" for this machine only) and
     * `port` (0 picks a free one). It answers connections on a thread of its own until stopped. */
    typedef struct mapsql_server mapsql_server;
    MAPSQL_API int mapsql_server_start(const char *uri, const char *address, int port,
                                       mapsql_server **server);
    MAPSQL_API int mapsql_server_port(mapsql_server *server);
    /* The error that stopped mapsql_server_start, when it returned one. */
    MAPSQL_API const char *mapsql_server_errmsg(mapsql_server *server);
    /* Stops the server, closes its connections and frees it (NULL is fine). */
    MAPSQL_API int mapsql_server_stop(mapsql_server *server);

#ifdef __cplusplus
}
#endif

#endif /* MAPSQL_H */
